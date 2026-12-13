#pragma once

// Internal policy for the authenticated prepared fixture only. The VM owner
// still binds the same typed permit; no guest-visible provider, control wire,
// syscall, or inherited descriptor is added.
#include "server/scoped_app_external_permits.hpp"

#include <poll.h>

namespace neura::testing {

class PreparedScopedPermits {
    using Registry = server::ScopedAppRegistry;
    using Receipt = Registry::Receipt;
    using Gate = server::ScopedAppExternalPermits;
    using Publish = server::ScopedAppExternal::Publish;
public:
    explicit PreparedScopedPermits(Registry& registry) : scopes_(registry), gate_(registry, 1) {}

    int descriptor() const { return gate_.descriptor(); }

    static bool handles(std::string_view target) {
        return target == "/?external-hold" || target == "/?external-witness" ||
               target == "/?external-reuse" || target == "/?external-reuse-after-reset" ||
               target == "/?external-fresh";
    }

    bool cancel(Registry::Key key) {
        const bool controlled = hold_ && hold_->receipt.request == key && scopes_.permit_deadline(hold_->receipt);
        const bool cancelled = gate_.cancel(key);
        if (controlled && cancelled) hold_->revoked_by_control = true;
        return cancelled;
    }
    bool cancellation_event(const nvm::Event& event) { return gate_.cancellation_event(event); }

    // 'hold' leaves a real notification queued on the sole admitted eventfd.
    // 'witness' is a separate authorized scope proving that exact condition.
    // These test controls neither wake nor mutate the held task.
    void permit(const Receipt& receipt, std::string_view target) {
        if (target == "/?external-hold") {
            demand(!hold_, "duplicate held detached permit");
            hold_ = Hold{receipt, publish(receipt), gate_.physical_stats().late};
            return;
        }
        if (target == "/?external-witness") {
            demand(!witness_, "duplicate witness for a prepared detached receipt");
            witness_ = receipt;
            return;
        }
        if (target == "/?external-reuse" || target == "/?external-reuse-after-reset") {
            const auto stats = gate_.physical_stats();
            demand(!hold_ && retired_ && retired_->ready() == Publish::Closed &&
                   stats.physical_pending == 0 && stats.late != 0,
                   "old detached receipt still retained the current child slot");
            if (target == "/?external-reuse-after-reset")
                demand(retired_by_control_, "reset test did not revoke a live receipt through NWM2 Cancel");
            (void)publish(receipt);
            return;
        }
        if (target == "/?external-fresh") {
            const auto stats = gate_.physical_stats();
            demand(!hold_ && !retired_ && stats.physical_pending == 0 && stats.completed == 0 &&
                   stats.late == 0 && stats.closed == 0,
                   "replacement authenticated child inherited detached receipt state");
            (void)publish(receipt);
            return;
        }
        throw std::logic_error("unexpected controlled prepared permit route");
    }

    // Owner receives control, then expires the scope, then polls readiness.
    // No detached permit path may settle inline or bypass the true VM checks.
    void service() {
        if (witness_ && !scopes_.permit_deadline(*witness_)) witness_.reset();
        if (hold_ && scopes_.permit_deadline(hold_->receipt)) {
            if (witness_) {
                pollfd watch{descriptor(), POLLIN, 0};
                int signalled;
                do { signalled = ::poll(&watch, 1, 0); } while (signalled < 0 && errno == EINTR);
                demand(hold_->receipt.owner != witness_->owner && watch.fd >= 0 &&
                       signalled == 1 && (watch.revents & POLLIN) &&
                       gate_.physical_stats().physical_pending == 1,
                       "no distinct live scope with a genuine queued child completion");
                if (scopes_.settle(*witness_) || !scopes_.permit_deadline(*witness_)) witness_.reset();
            }
            return;
        }
        gate_.service();
        if (hold_) {
            const auto stats = gate_.physical_stats();
            demand(stats.physical_pending == 0 && stats.late == hold_->late_before + 1 &&
                   hold_->completion.ready() == Publish::Closed,
                   "retired prepared scope did not consume exactly its stale physical notification");
            retired_ = std::move(hold_->completion);
            retired_by_control_ = hold_->revoked_by_control;
            hold_.reset();
        }
    }

    void drain() {
        service();
        const int old = descriptor();
        gate_.begin_drain(Registry::Clock::now());
        if (old >= 0) {
            pollfd fd{old, POLLIN, 0};
            int checked;
            do { checked = ::poll(&fd, 1, 0); } while (checked < 0 && errno == EINTR);
            demand(checked == 1 && (fd.revents & POLLNVAL), "prepared drain left the kernel mailbox descriptor open");
        }
        const auto stats = gate_.physical_stats();
        demand(!hold_ && !witness_ && stats.physical_pending == 0 && stats.mailbox_closed &&
               descriptor() < 0 && (!retired_ || retired_->ready() == Publish::Closed),
               "prepared worker drain left its physical mailbox or old producer open");
    }

private:
    struct Hold {
        Receipt receipt;
        Gate::Completion completion;
        std::uint64_t late_before;
        bool revoked_by_control = false;
    };

    static void demand(bool condition, const char* error) {
        if (!condition) throw std::runtime_error(error);
    }

    Gate::Completion publish(const Receipt& receipt) {
        demand(gate_.begin(receipt) == Gate::Admission::Staged,
               "typed prepared permit could not acquire the bounded physical credit");
        auto completed = gate_.take_completion(receipt);
        demand(completed && completed->ready() == Publish::Queued,
               "confirmed prepared child did not queue its detached readiness");
        return std::move(*completed);
    }

    Registry& scopes_;
    Gate gate_;
    std::optional<Hold> hold_{};
    std::optional<Receipt> witness_{};
    std::optional<Gate::Completion> retired_{};
    bool retired_by_control_ = false;
};

} // namespace neura::testing
