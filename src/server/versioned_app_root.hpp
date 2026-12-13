#pragma once

#include "server/bodyless_app_exchange.hpp"
#include "server/scoped_app_external.hpp"

#include <algorithm>
#include <bit>
#include <thread>

namespace neura::server {

// Internal M7 staging profile, not a server mode. One owner steps this
// service root and its independent, verified reference executions. Only the
// selected copied scalar is retained between scopes; the program heap,
// globals, host providers, request arguments and response never cross.
class VersionedAppRoot {
public:
    using Clock = std::chrono::steady_clock;
    static constexpr std::uint32_t schema_version = 1;
    struct Snapshot {
        std::uint64_t revision;
        std::int64_t value;
        bool operator==(const Snapshot&) const = default;
    };
    struct Config {
        std::uint32_t concurrent = 2;
        RequestExecution::Limits execution{32, 200'000, 65'536, 4, 8, 32};
    };
    enum class Result { Response, Conflict, Timeout, Cancelled, Fault };
    struct Outcome {
        Result result;
        std::optional<BodylessAppExchange::Response> response{};
    };

    struct Ticket {
    private:
        friend class VersionedAppRoot;
        Ticket(std::uint32_t slot, RequestExecution::Dispatch::Id identity)
            : slot_(slot), identity_(std::move(identity)) {}
        std::uint32_t slot_;
        RequestExecution::Dispatch::Id identity_;
    };

    explicit VersionedAppRoot(std::shared_ptr<const nvr::Image> image, std::int64_t initial, Config config,
                              bool local_external_fixture = false)
        : image_(std::move(image)), config_(checked(config)), retained_(charges(config_, config_.concurrent)),
          dispatch_(std::make_shared<RequestExecution::Dispatch>(config_.concurrent,
                                      nvm::ResourceBudget(nvm::ResourceBudget::unlimited()))),
          slots_(config_.concurrent), selected_{0, initial} {
        if (!image_ || !image_->transferable_layouts || image_->native_library || !image_->callbacks.empty())
            throw std::invalid_argument("versioned App root requires a verified scoped image without native bindings");
        const bool declares_external = std::ranges::any_of(image_->imports, [](const auto& import) {
            return import.name == ScopedAppExternal::service_name && import.interface_version == 1;
        });
        if (local_external_fixture != declares_external)
            throw std::invalid_argument("local external App profile and typed import must agree");
        if (local_external_fixture) external_ = std::make_unique<ScopedAppExternal>(config_.concurrent);
        nvm::ServerRequest probe;
        probe.method = "GET";
        probe.target = "/";
        probe.scheme = "http";
        const auto scope = std::make_shared<Scope>();
        if (external_) scope->external = external_->open(Clock::now());
        const auto exchange = std::make_shared<BodylessAppExchange>(std::move(probe), response_bytes, response_bytes, true);
        // Verify this exact provider/IR profile without running application code.
        RequestExecution admission_check(image_, {}, bindings(scope, exchange), config_.execution, [](auto) {});
    }

    VersionedAppRoot(const VersionedAppRoot&) = delete;
    VersionedAppRoot& operator=(const VersionedAppRoot&) = delete;
    VersionedAppRoot(VersionedAppRoot&&) = delete;
    VersionedAppRoot& operator=(VersionedAppRoot&&) = delete;

    Snapshot snapshot() const { require_owner(); return selected_; }
    auto budget() const { require_owner(); return retained_.snapshot(); }

    // Private fixture producer surface. There is no way for the App to
    // obtain a ticket, descriptor or capability outside the exact import.
    std::optional<ScopedAppExternal::Producer> external_producer(const Ticket& ticket) {
        require_owner();
        const auto* slot = find(ticket);
        if (!external_ || !slot || slot->outcome || !slot->scope->external) return {};
        return external_->take_producer(*slot->scope->external);
    }
    std::optional<ScopedAppExternal::Stats> external_stats() const {
        require_owner();
        if (!external_) return {};
        return external_->stats();
    }
    int external_descriptor() const {
        require_owner();
        return external_ ? external_->descriptor() : -1;
    }

    // Readiness collection alone never advances an execution. The normal
    // owner still arbitrates its deadlines before running a resumed slice.
    void service_external() {
        require_owner();
        if (external_) external_->service(Clock::now());
    }

    std::optional<Ticket> admit(nvm::ServerRequest request, Clock::time_point deadline) {
        require_owner();
        const auto now = Clock::now();
        if (drain_ || deadline <= now || deadline - now > std::chrono::seconds(5) ||
            !BodylessAppExchange::supported(request, true) || !fits_request(request)) return std::nullopt;
        for (std::uint32_t index = 0; index < slots_.size(); ++index) {
            auto& slot = slots_[index];
            if (slot.scope) continue;
            auto reservation = retained_.try_reserve(charges(config_, 1));
            if (!reservation) return std::nullopt;
            auto scope = std::make_shared<Scope>();
            scope->base = selected_;
            scope->deadline = deadline;
            if (external_) scope->external = external_->open(deadline);
            auto exchange = std::make_shared<BodylessAppExchange>(std::move(request), response_bytes, response_bytes, true);
            auto run = std::make_unique<RequestExecution>(image_, std::span<const std::string>{},
                bindings(scope, exchange), config_.execution, [this, index, exchange](auto event) {
                    finish(slots_[index], exchange->take_response(), std::move(event));
                });
            if (Clock::now() >= deadline) return std::nullopt;
            if (auto id = dispatch_->admit(run)) {
                (void)reservation->commit();
                slot = Slot{std::move(scope), id, std::move(reservation), {}};
                return Ticket(index, std::move(id));
            }
            return std::nullopt;
        }
        return std::nullopt;
    }

    bool cancel(const Ticket& ticket) {
        require_owner();
        auto* slot = find(ticket);
        return slot && stop(*slot, Result::Cancelled);
    }

    // Drain rejects new scopes; already admitted work may complete until
    // its original deadline or the separate drain cutoff.
    void begin_drain(Clock::time_point cutoff) {
        require_owner();
        if (!drain_ || cutoff < *drain_) drain_ = cutoff;
        dispatch_->drain();
        if (external_) external_->begin_drain(*drain_);
    }

    bool run_one() {
        require_owner();
        const auto now = Clock::now();
        for (auto& slot : slots_) {
            if (!slot.scope || slot.outcome) continue;
            if (now >= slot.scope->deadline) stop(slot, Result::Timeout);
            else if (drain_ && now >= *drain_) stop(slot, Result::Cancelled);
        }
        service_external();
        return dispatch_->run_one([&](RequestExecution& run, const auto& ticket, bool cancelled) {
            try {
                return run.step(ticket, cancelled, dispatch_);
            } catch (const std::exception&) {
                // A driver invariant failure is not a recoverable request
                // exception: fault this scope and close the embedding root.
                auto found = std::ranges::find_if(slots_, [&](const Slot& slot) { return slot.identity == ticket.id; });
                if (found == slots_.end()) throw;
                revoke_external(*found->scope);
                found->scope->draft.reset();
                found->outcome = Outcome{Result::Fault};
                begin_drain(Clock::now());
                return RequestExecution::Dispatch::Step::Finish;
            }
        });
    }

    std::optional<Outcome> take(const Ticket& ticket) {
        require_owner();
        auto* slot = find(ticket);
        if (!slot || !slot->outcome) return std::nullopt;
        auto result = std::move(slot->outcome);
        *slot = {}; // Delivery/retirement relinquishes the admission credit.
        return result;
    }

    bool staged(const Ticket& ticket) { // Diagnostic for deterministic scope-boundary tests.
        require_owner();
        const auto* slot = find(ticket);
        return slot && !slot->outcome && slot->scope->draft.has_value();
    }

private:
    void require_owner() const {
        if (owner_ != std::this_thread::get_id()) throw std::logic_error("versioned App root used outside its owner");
    }

    struct Scope {
        Snapshot base{};
        Clock::time_point deadline{};
        std::optional<std::int64_t> draft{};
        std::optional<Result> stop{};
        std::shared_ptr<ScopedAppExternal::Owner> external;
    };
    struct Slot {
        std::shared_ptr<Scope> scope{};
        RequestExecution::Dispatch::Id identity{};
        std::optional<nvm::ResourceBudget::Lease> credit{};
        std::optional<Outcome> outcome{};
    };

    class StateProvider final : public AsyncRequestService {
    public:
        static constexpr std::string_view read_name = "neura.service.preview.read_i64";
        static constexpr std::string_view stage_name = "neura.service.preview.stage_i64";

        StateProvider(std::shared_ptr<Scope> scope, bool stage)
            : scope_(std::move(scope)), stage_(stage),
              signature_{std::string(stage ? stage_name : read_name), 1,
                         stage ? std::vector<nvm::HostType>{i64} : std::vector<nvm::HostType>{},
                         stage ? nvm::HostType{} : i64, {nvr::TypeKind::Unsigned, 32}} {}

        const nvm::HostSignature& signature() const override { return signature_; }
        Started begin_async(const nvm::HostRequest& request, std::shared_ptr<RequestReadiness>) override {
            const auto failure = [](std::uint32_t error) { return nvm::HostCompletion::failed({error, {}, {}}); };
            if (scope_->stop || Clock::now() >= scope_->deadline) return failure(nvm::host_error::timed_out);
            if (!stage_) return nvm::HostCompletion::ok({std::bit_cast<std::uint64_t>(scope_->base.value), {}, {}});
            if (scope_->draft || request.arguments.size() != 1) return failure(nvm::host_error::invalid_input);
            scope_->draft = std::bit_cast<std::int64_t>(request.arguments.front().bits);
            return nvm::HostCompletion::ok();
        }

    private:
        inline static const nvm::HostType i64{nvr::TypeKind::Signed, 64};
        const std::shared_ptr<Scope> scope_; // No route back to the live root.
        const bool stage_;
        const nvm::HostSignature signature_;
    };

    static constexpr std::size_t request_bytes = 2048, response_bytes = 512, response_credit = 4096;

    static Config checked(Config c) {
        if (!c.concurrent || c.concurrent > 16 || !c.execution.steps_per_turn || c.execution.steps_per_turn > 1024 ||
            !c.execution.max_steps || c.execution.max_steps > 1'000'000 ||
            !c.execution.max_heap_cells || c.execution.max_heap_cells > 262144 ||
            !c.execution.max_pending || c.execution.max_pending > 8 || !c.execution.max_tasks || c.execution.max_tasks > 32 ||
            c.execution.max_queued_messages > 256)
            throw std::invalid_argument("invalid versioned App root configuration");
        return c;
    }

    static nvm::ResourceAmounts charges(const Config& c, std::uint32_t scopes) {
        nvm::ResourceAmounts amounts{};
        amounts[static_cast<std::size_t>(nvm::RetainedResource::QueuedWork)] = scopes;
        amounts[static_cast<std::size_t>(nvm::RetainedResource::ManagedBytes)] = scopes * (request_bytes + response_credit);
        amounts[static_cast<std::size_t>(nvm::RetainedResource::HeapCells)] = scopes * c.execution.max_heap_cells;
        amounts[static_cast<std::size_t>(nvm::RetainedResource::Tasks)] = scopes * c.execution.max_tasks;
        amounts[static_cast<std::size_t>(nvm::RetainedResource::ChannelSlots)] = scopes * c.execution.max_queued_messages;
        amounts[static_cast<std::size_t>(nvm::RetainedResource::PendingOperations)] = scopes * c.execution.max_pending;
        return amounts;
    }

    static bool fits_request(const nvm::ServerRequest& request) {
        std::size_t left = request_bytes;
        const auto fits = [&](std::string_view value) {
            if (left < sizeof(std::string) || value.size() > left - sizeof(std::string)) return false;
            left -= sizeof(std::string) + value.size();
            return true;
        };
        if (!fits(request.method) || !fits(request.target) || !fits(request.request_id) || !fits(request.peer) ||
            !fits(request.scheme)) return false;
        for (const auto& [name, value] : request.headers) if (!fits(name) || !fits(value)) return false;
        return true;
    }

    RequestExecution::Services bindings(const std::shared_ptr<Scope>& scope,
                                         std::shared_ptr<BodylessAppExchange> exchange) const {
        RequestExecution::Services providers;
        providers.push_back(std::make_unique<StateProvider>(scope, false));
        providers.push_back(std::make_unique<StateProvider>(scope, true));
        if (external_) providers.push_back(external_->provider(scope->external));
        return BodylessAppExchange::bind_local(*image_, std::move(exchange), std::move(providers),
                                               BodylessAppExchange::Profile::VersionedPreview);
    }

    Slot* find(const Ticket& ticket) {
        if (ticket.slot_ >= slots_.size()) return nullptr;
        auto& slot = slots_[ticket.slot_];
        return slot.identity == ticket.identity_ ? &slot : nullptr;
    }

    void revoke_external(Scope& scope) {
        if (external_ && scope.external) external_->revoke(*scope.external);
    }

    bool stop(Slot& slot, Result reason) {
        if (slot.outcome || slot.scope->stop) return false;
        // The driver probes ready external work during cancellation.
        // Revoke first, including hints that have already been latched.
        revoke_external(*slot.scope);
        if (!dispatch_->cancel(slot.identity)) return false;
        slot.scope->stop = reason;
        return true;
    }

    void finish(Slot& slot, std::optional<BodylessAppExchange::Response> response, std::optional<nvm::Event> event) {
        auto& scope = *slot.scope;
        const auto now = Clock::now();
        if (scope.stop) slot.outcome = Outcome{*scope.stop};
        else if (now >= scope.deadline) slot.outcome = Outcome{Result::Timeout};
        else if (drain_ && now >= *drain_) slot.outcome = Outcome{Result::Cancelled};
        else if (!event || event->kind != nvm::Event::Kind::Completed || event->status || !response)
            slot.outcome = Outcome{Result::Fault};
        else if (!scope.draft || response->status < 200 || response->status > 299)
            slot.outcome = Outcome{Result::Response, std::move(response)};
        else if (scope.base.revision != selected_.revision || selected_.revision == UINT64_MAX)
            slot.outcome = Outcome{Result::Conflict};
        else {
            slot.outcome = Outcome{Result::Response, std::move(response)};
            // Linearize the selected-state mutation and release of a
            // successful response only here, after all child scopes ended.
            selected_ = {selected_.revision + 1, *scope.draft};
        }
        // Never retain provider payloads or objects in the root state.
        // A successful commit is decided before retiring its route; for a
        // previously revoked scope, the guards above forbid that commit.
        scope.draft.reset();
        revoke_external(scope);
    }

    const std::thread::id owner_ = std::this_thread::get_id();
    const std::shared_ptr<const nvr::Image> image_;
    const Config config_;
    nvm::ResourceBudget retained_;
    std::unique_ptr<ScopedAppExternal> external_;
    const std::shared_ptr<RequestExecution::Dispatch> dispatch_;
    std::vector<Slot> slots_;
    Snapshot selected_;
    std::optional<Clock::time_point> drain_;
};

} // namespace neura::server
