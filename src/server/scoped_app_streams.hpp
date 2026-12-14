#pragma once

#include "server/scoped_stream_lease.hpp"
#include "server/scoped_stream_profile.hpp"

namespace neura::server {

// One VM owner adapts the new v2 App host operations to connection-owned
// stream leases. The existing buffered registry still owns assignment,
// original deadlines, scope identity, cancellation and request-slot reuse.
class ScopedAppStreams {
public:
    using Registry = ScopedAppRegistry;
    using Clock = Registry::Clock;
    using Lease = ScopedStreamLease;
    using Operation = ScopedStreamProfileV2::Operation;
    struct Admission { Registry::Key key; std::shared_ptr<Lease> writer; };

    std::optional<Admission> enqueue(std::string_view target, Clock::time_point deadline,
                                     std::optional<std::string> body = {}) {
        routes_.require_owner();
        if (body.has_value() != (profile_ ? profile_->duplex() : true)) return {};
        const auto key = routes_.enqueue(target, deadline, std::move(body));
        if (!key) return {};
        auto& slot = slots_.at(key->slot);
        if (slot.writer) throw std::logic_error("scoped stream route retained a prior writer");
        try {
            slot.writer = std::shared_ptr<Lease>(new Lease(*key, deadline));
        } catch (...) {
            (void)routes_.cancel(*key);
            (void)routes_.take(*key);
            throw;
        }
        slot.key = *key;
        return Admission{*key, slot.writer};
    }

    // Receive/Permit still use the existing typed authorities. Calls to
    // this method must be the authoritative HostRequest from advance_slice.
    bool handle(const nvm::Event& event) {
        routes_.require_owner();
        if (event.kind != nvm::Event::Kind::HostRequest || !event.overlapping || event.started) return false;
        if (!profile_) return false;
        return handle_mapped(event,profile_->operation(event.request.import));
    }

private:
    friend class ScopedLookupVm;
    bool handle_mapped(const nvm::Event& event, Operation operation) {
        routes_.require_owner();
        if (!event.overlapping || event.started || event.kind != nvm::Event::Kind::HostRequest ||
            (operation != Operation::Open && operation != Operation::Chunk && operation != Operation::Close)) return false;
        const auto origin = routes_.live_origin(event);
        const auto& args = event.request.arguments;
        if (!origin || args.size() != (operation == Operation::Close ? 1u : 2u)) return false;
        auto* route = routes_.owned(event, args[0].bits, Registry::State::Permitted);
        if (!route) { reject(event, nvm::host_error::cancelled); return true; }
        const auto index = static_cast<std::size_t>(route - routes_.slots_.data());
        auto& slot = slots_[index];
        if (!slot.writer || !slot.key || slot.wait) return false;
        const auto kind = operation == Operation::Open ? Lease::Kind::Open :
            operation == Operation::Chunk ? Lease::Kind::Chunk : Lease::Kind::Finish;
        const Lease::Receipt receipt{*slot.key, *origin, event.request.sequence, kind};
        if ((operation == Operation::Open && (slot.phase != Phase::Initial || args[1].bits != 200)) ||
            (operation != Operation::Open && slot.phase != Phase::Streaming)) {
            reject(event, nvm::host_error::unsupported);
            return true;
        }

        // Before any writer can own an irreversible operation, apply
        // the canonical request allowance check to the actual VM receipt.
        slot.wait = receipt;
        if (routes_.vm_.cancel_scoped_app_at_budget_checkpoint(origin->task, origin->scope, event.request.sequence)) {
            slot.writer->disconnect();
            route->stop = Registry::Result::BudgetExhausted;
            return true; // The VM's cancellation event owns logical completion.
        }
        if (operation == Operation::Close) {
            // Guest close requests intent only. The real Finish can be
            // published after this exact structured request quiesces.
            slot.close = receipt;
            slot.phase = Phase::Closing;
            slot.wait.reset();
            routes_.vm_.deliver(receipt.sequence, nvm::HostCompletion::ok());
            return true;
        }
        const auto bytes = operation == Operation::Chunk ? std::string_view(args[1].bytes) : std::string_view{};
        const auto valid = operation != Operation::Chunk ||
            (!bytes.empty() && bytes.size() <= Lease::chunk_limit && nvr::valid_utf8(bytes));
        if (!valid || !slot.writer->publish({receipt, std::string(bytes)})) {
            slot.wait.reset();
            const auto code = slot.writer->terminal() == Lease::Terminal::Pending
                ? nvm::host_error::too_large : nvm::host_error::cancelled;
            slot.writer->disconnect();
            reject(event, code);
            return true;
        }
        slot.phase = operation == Operation::Open ? Phase::Opening : Phase::Streaming;
        return true;
    }

public:
    bool cancellation_event(const nvm::Event& event) {
        routes_.require_owner();
        if (event.kind != nvm::Event::Kind::Cancel) return false;
        for (auto& slot : slots_) {
            if (!slot.wait || slot.wait->sequence != event.sequence) continue;
            auto* route = routes_.find(slot.wait->request);
            if (!route || route->owner != slot.wait->scope) return false;
            slot.writer->disconnect();
            if (!route->stop) route->stop = Registry::Result::Cancelled;
            slot.wait.reset();
            reject(event, nvm::host_error::cancelled);
            return true;
        }
        return routes_.cancellation_event(event);
    }

    bool cancel(Registry::Key key) {
        routes_.require_owner();
        const auto* slot = exact(key);
        if (!slot) return false;
        slot->writer->disconnect();
        return routes_.cancel(key);
    }

    void begin_drain(Clock::time_point cutoff) {
        routes_.require_owner();
        for (const auto& slot : slots_) if (slot.writer) slot.writer->tighten(cutoff);
        routes_.begin_drain(cutoff);
    }

    void service() {
        routes_.require_owner();
        routes_.expire();
        for (auto& slot : slots_) {
            if (!slot.key || !slot.writer) continue;
            auto* route = routes_.find(*slot.key);
            if (!route) throw std::logic_error("scoped stream lost its owned route");
            const auto ended = routes_.vm_.scoped_host_run_failed();
            if (ended || route->stop) slot.writer->disconnect();
            const auto ack = slot.writer->collect();
            if (ack && ack->receipt.kind != Lease::Kind::Finish) {
                if (slot.wait != ack->receipt || route->owner != ack->receipt.scope)
                    throw std::logic_error("scoped stream writer settled the wrong request event");
                if (ended || route->stop) continue;
                if (!ack->success) {
                    (void)cancel(*slot.key);
                    continue; // Retain until the VM acknowledges cancellation.
                }
                if (routes_.vm_.scoped_host_request_scope(ack->receipt.scope.task, ack->receipt.sequence) != ack->receipt.scope.scope)
                    throw std::logic_error("writer ACK has no live VM scope");
                if (slot.phase == Phase::Opening) slot.phase = Phase::Streaming;
                slot.wait.reset();
                routes_.vm_.deliver(ack->receipt.sequence, nvm::HostCompletion::ok());
            }
            if (const auto terminal = slot.writer->terminal(); terminal == Lease::Terminal::Truncated ||
                terminal == Lease::Terminal::AbortedBeforePublication) {
                if (!ended && !route->stop) (void)routes_.cancel(*slot.key);
                continue;
            }
            if (!route->owner || ended || (slot.wait && !route->stop) ||
                routes_.vm_.scoped_host_task_live(route->owner->task, route->owner->scope)) continue;
            if (!route->stop && slot.phase == Phase::Closing && slot.close && route->owner == slot.close->scope &&
                slot.writer->publish({*slot.close})) {
                slot.phase = Phase::Finishing;
            } else if (slot.phase != Phase::Finishing) slot.writer->disconnect();
        }
    }

    bool quiescent() const {
        routes_.require_owner();
        return routes_.quiescent() && std::ranges::all_of(slots_, [](const Slot& slot) {
            return !slot.key && !slot.writer && !slot.wait && !slot.close;
        });
    }

    std::optional<Lease::Terminal> take(Registry::Key key) {
        routes_.require_owner();
        auto* slot = exact(key);
        if (!slot) return {};
        const auto terminal = slot->writer->terminal();
        if (terminal == Lease::Terminal::Pending || !slot->writer->idle() ||
            (slot->wait && !routes_.vm_.scoped_host_run_failed()) || !routes_.take(key)) return {};
        *slot = Slot{};
        return terminal;
    }

private:
    friend class ScopedStreamingAppV2;
    ScopedAppStreams(Registry& routes, const ScopedStreamProfileV2& profile)
        : ScopedAppStreams(routes,&profile) {}

    ScopedAppStreams(Registry& routes, const ScopedStreamProfileV2* profile)
        : routes_(routes), profile_(profile), slots_(routes.slots_.size()) {
        if (!routes_.uses_live_clock()) throw std::invalid_argument("live scoped streaming does not support synthetic clocks");
    }

    ~ScopedAppStreams() {
        // Late writers retain only copy-out state, never the VM.
        for (const auto& slot : slots_) if (slot.writer) slot.writer->disconnect();
    }

    enum class Phase { Initial, Opening, Streaming, Closing, Finishing };
    struct Slot {
        std::optional<Registry::Key> key;
        std::shared_ptr<Lease> writer;
        std::optional<Lease::Receipt> wait, close;
        Phase phase = Phase::Initial;
    };

    Slot* exact(Registry::Key key) {
        return key.slot < slots_.size() && slots_[key.slot].key == key ? &slots_[key.slot] : nullptr;
    }

    void reject(const nvm::Event& event, std::uint32_t code) {
        routes_.vm_.deliver(event.kind == nvm::Event::Kind::Cancel ? event.sequence : event.request.sequence,
                            nvm::HostCompletion::failed({code, {}, {}}));
    }

    Registry& routes_;
    const ScopedStreamProfileV2* const profile_;
    std::vector<Slot> slots_;
};

} // namespace neura::server
