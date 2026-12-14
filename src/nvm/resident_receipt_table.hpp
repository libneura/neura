#pragma once

#include "parallel_workers.hpp"
#include "resident_issue_replay.hpp"
#include "resident_close_cohort.hpp"

#include <algorithm>

namespace neura::nvm::parallel_trace {

// Independent prepublication prerequisite for a bounded, ordinary scoped
// run. The canonical VM still owns all frames, scopes and scheduler effects.
// This table is single-owner and does not mutate the worker coordinator.
// It keeps physical run/slot/generation facts out of the trace while matching
// them to exact logical children before accepting their proposed endings.
class ResidentReceiptTable final {
public:
    using Issue = ResidentIssueReplay::Issue;
    using LiveIssue = ResidentIssueReplay::LiveIssue;
    using Terminal = ResidentIssueReplay::Terminal;
    static constexpr std::size_t max_live = 32;
    static constexpr std::size_t max_records = 256;

    struct Lease {
        std::uint64_t run, child, generation;
        std::size_t slot;
        bool operator==(const Lease&) const = default;
    };

    class AdmittedArchive {
    public:
        AdmittedArchive(AdmittedArchive&&) noexcept = default;
        AdmittedArchive& operator=(AdmittedArchive&&) = delete;
    private:
        friend class ResidentReceiptTable;
        AdmittedArchive(std::unique_ptr<Gate> gate, std::size_t limit, bool scalar_envelope, bool close_cohort)
            : gate_(std::move(gate)), limit_(limit), scalar_envelope_(scalar_envelope), close_cohort_(close_cohort) {}
        std::unique_ptr<Gate> gate_;
        const std::size_t limit_;
        const bool scalar_envelope_, close_cohort_;
    };

    // A replay embedding can check this before creating a VM, acquiring a
    // worker/incarnation, or publishing task zero. The resulting capsule
    // owns precisely the decoded content that passed semantic admission.
    [[nodiscard]] static AdmittedArchive admit_archive(std::span<const std::uint8_t> bytes, Manifest manifest,
                                                        std::size_t records, std::size_t live, bool scalar_envelope = false, bool close_cohort = false) {
        const auto limit = profile_bound(live, scalar_envelope, close_cohort);
        auto archive = decode(bytes, manifest, bound(records, max_records));
        verify_archive(archive, limit, scalar_envelope, close_cohort);
        return AdmittedArchive(std::unique_ptr<Gate>(new Gate(std::move(archive))), limit, scalar_envelope, close_cohort);
    }

    ResidentReceiptTable(Manifest manifest, std::size_t records, std::size_t live,
                         std::uint64_t coordinator_incarnation, bool scalar_envelope = false, bool close_cohort = false)
        : journal_(std::in_place, manifest, bound(records, max_records)),
          limit_(profile_bound(live, scalar_envelope, close_cohort)), run_(incarnation(coordinator_incarnation)), scalar_envelope_(scalar_envelope), close_cohort_(close_cohort) {}
    ResidentReceiptTable(AdmittedArchive&& archive, std::uint64_t coordinator_incarnation)
        : gate_(std::move(archive.gate_)), limit_(archive.limit_), run_(incarnation(coordinator_incarnation)),
          scalar_envelope_(archive.scalar_envelope_), close_cohort_(archive.close_cohort_) {
        if (!gate_) throw InvalidCapture("resident admitted archive was already bound");
    }
    ResidentReceiptTable(const ResidentReceiptTable&) = delete;
    ResidentReceiptTable& operator=(const ResidentReceiptTable&) = delete;
    ~ResidentReceiptTable() { abandon(); }

    [[nodiscard]] Lease prepare_issue(const Issue& issue, const LiveIssue& live,
                                      std::optional<std::uint32_t> operand = std::nullopt) {
        if (state_ != State::open || pending_ || channel_pending_count_ || (close_cohort_ && !cohort_.channel) || !live.owns_live_scope || !live.capacity_checked ||
            issue.parent != live.parent || issue.scope != live.owning_scope || issue.child != live.next_child ||
            issue.child != next_child_ || issue.tick < last_tick_ || !valid_issue(issue) ||
            operand.has_value() != scalar_envelope_ || (operand && (issue.arity != 1 || !issue.joinable ||
            issue.parent || issue.child > 2 || (scopes_used_ && scope_owners_[0].scope != issue.scope))))
            refuse("resident table issue lacks exact canonical admission");
        const auto available = std::span(slots_).first(limit_);
        if (issue.parent && std::ranges::none_of(available, [&](const auto& candidate) {
                return candidate && candidate->native && candidate->lease.child == issue.parent;
            }))
            refuse("spawn parent is not an actual live resident table receipt");
        if (!can_use_scope(scope_owners_, scopes_used_, issue.scope, issue.parent))
            refuse("resident table scope belongs to another canonical task");
        const auto fit = std::ranges::find_if(available, [](const auto& slot) { return !slot; });
        if (fit == available.end()) refuse("resident receipt table is full before issue");
        const auto index = static_cast<std::size_t>(fit - available.begin());
        const auto operation = issue_operation(issue, operand, close_cohort_);
        const Lease lease{run_, issue.child, issue.child, index};
        std::optional<Journal::Ticket> terminal;
        if (gate_) {
            if (gate_->commit(operation).status != GateStatus::committed)
                refuse("resident table issue diverged before publication");
        } else {
            auto first = journal_->reserve();
            auto finish = journal_->reserve();
            if (!first || !finish) refuse("resident table cannot reserve issue plus its terminal");
            issue_credit_.emplace(std::move(*first));
            terminal.emplace(std::move(*finish));
        }
        fit->emplace(Slot{lease, issue, std::nullopt, std::move(terminal)});
        pending_ = Prepared{Stage::issue, lease, operation};
        return lease;
    }

    void publish_issue(Lease lease, const ParallelWorkers::Task& accepted) {
        auto& slot = validate_pending(Stage::issue, lease);
        if (accepted.incarnation != run_ || accepted.payload != lease.child || !accepted.generation || slot.native)
            refuse("resident table publication disagreed with the exact strict coordinator");
        commit(issue_credit_);
        slot.native = accepted;
        note_scope(scope_owners_, scopes_used_, slot.issue.scope, slot.issue.parent);
        ++next_child_;
        last_tick_ = pending_->operation.result;
        pending_.reset();
    }

    void prepare_terminal(Lease lease, const Terminal& result, ParallelWorkers& coordinator,
                          std::size_t worker, const ParallelWorkers::Claim& actual) {
        if (state_ != State::open || pending_ || channel_pending_count_ || (close_cohort_ && !cohort_.closed) || result.child != lease.child || result.tick < last_tick_)
            refuse("resident table terminal no longer belongs to this transition");
        auto& slot = require(lease);
        if (std::ranges::any_of(slots_, [lease](const auto& candidate) {
                return candidate && candidate->issue.parent == lease.child;
            }))
            refuse("resident parent cannot complete with a live structured child");
        if (!slot.native || *slot.native != actual.task() || !coordinator.owns_claim(worker, actual))
            refuse("resident table terminal did not own the original strict task/generation");
        const auto operation = terminal_operation(slot.issue, result, scalar_envelope_, close_cohort_);
        if (gate_ && gate_->commit(operation).status != GateStatus::committed)
            refuse("resident table terminal diverged before completing its real claim");
        pending_ = Prepared{Stage::terminal, lease, operation};
    }

    // Call only after the canonical result write and exact native
    // completion succeeded. A lost/refused native completion aborts.
    void publish_terminal(Lease lease, bool actual_completion) {
        auto& slot = validate_pending(Stage::terminal, lease);
        if (!actual_completion) refuse("resident table lost its exact native terminal publication");
        commit(slot.terminal);
        last_tick_ = pending_->operation.site;
        slots_[lease.slot].reset();
        pending_.reset();
    }

    void prepare_channel(std::span<const ResidentCloseEvent> batch) {
        if (!close_cohort_ || state_ != State::open || pending_ || channel_pending_count_ ||
            !cohort_.accepts(batch) || batch.front().tick < last_tick_)
            refuse("resident close cohort transaction is not eligible");
        if (batch.front().kind == ResidentCloseEvent::Kind::Park) {
            const auto& e = batch.front();
            if (std::ranges::none_of(slots_, [&](const auto& slot) {
                    return slot && slot->native && slot->issue.child == e.waiter && slot->issue.scope == e.value;
                })) refuse("receiver has no exact live child receipt");
        }
        if (gate_) {
            for (std::size_t i = 0; i < batch.size(); ++i) {
                const auto* expected = gate_->next_operation(i);
                if (!expected || *expected != channel_operation(batch[i]))
                    refuse("resident close cohort diverged before publication");
            }
        } else {
            for (std::size_t i = 0; i < batch.size(); ++i) {
                auto credit = journal_->reserve();
                if (!credit) refuse("resident close cohort could not reserve every row");
                channel_credits_[i].emplace(std::move(*credit));
            }
        }
        std::ranges::copy(batch, channel_pending_.begin());
        channel_pending_count_ = batch.size();
    }

    void publish_channel() {
        if (!channel_pending_count_ || state_ != State::open)
            refuse("resident close cohort has no prepared publication");
        const auto batch = std::span(channel_pending_).first(channel_pending_count_);
        for (std::size_t i = 0; i < batch.size(); ++i) {
            const auto op = channel_operation(batch[i]);
            if (gate_ ? gate_->commit(op).status != GateStatus::committed
                      : !channel_credits_[i]->commit([&]() noexcept { return op; }))
                refuse("resident close cohort lost an authorized row");
            channel_credits_[i].reset();
        }
        cohort_.published(batch);
        last_tick_ = batch.front().tick;
        channel_pending_count_ = 0;
    }

    void finish(std::uint32_t status) {
        if (state_ != State::open || status != 0 || pending_ || channel_pending_count_ ||
            (close_cohort_ && !cohort_.closed) || next_child_ == 1 ||
            (scalar_envelope_ && next_child_ != 3) ||
            std::ranges::any_of(slots_, [](const auto& x) { return x.has_value(); }))
            refuse("resident table cannot seal a failed or unfinished strict run");
        if (gate_ ? gate_->finish(status).status != GateStatus::complete : !journal_->finish(status))
            refuse("resident table archive never reached its exact terminal");
        state_ = State::complete;
    }

    void abandon() noexcept {
        if (state_ != State::open) return;
        state_ = State::incomplete;
        if (journal_) journal_->mark_incomplete();
        issue_credit_.reset();
        for (auto& credit : channel_credits_) credit.reset();
        channel_pending_count_ = 0;
        for (auto& slot : slots_) slot.reset();
        pending_.reset();
    }

    [[nodiscard]] std::vector<std::uint8_t> encode() const {
        if (!journal_ || state_ != State::complete) throw InvalidCapture("resident table archive is not sealed capture");
        return journal_->encode();
    }

private:
    struct Slot {
        Lease lease;
        Issue issue;
        std::optional<ParallelWorkers::Task> native;
        std::optional<Journal::Ticket> terminal;
    };
    enum class Stage { issue, terminal };
    struct Prepared { Stage stage; Lease lease; Operation operation; };
    struct ScopeOwner { std::uint64_t scope, owner; };
    using KnownScopes = std::array<ScopeOwner, max_records / 2>;
    // A scope identity stays bound to its original owner after the last
    // recorded child ends. Each distinct scope has at least one issue, so
    // the same bounded journal also bounds this retained history.
    static std::size_t find_scope(const KnownScopes& known, std::size_t used, std::uint64_t id) noexcept {
        const auto candidates = std::span(known).first(used);
        const auto found = std::ranges::find(candidates, id, &ScopeOwner::scope);
        return static_cast<std::size_t>(found - candidates.begin());
    }
    static bool can_use_scope(const KnownScopes& known, std::size_t used, std::uint64_t id,
                              std::uint64_t owner) noexcept {
        const auto index = find_scope(known, used, id);
        return index < used ? known[index].owner == owner : used < known.size();
    }
    static void note_scope(KnownScopes& known, std::size_t& used, std::uint64_t id,
                           std::uint64_t owner) noexcept {
        if (find_scope(known, used, id) == used) known[used++] = {id, owner}; // validated in preparation
    }
    // The sibling-only phase implies one joinable i32 envelope. The low
    // 32 bits of Spawn.input bind its contents rather than a generic signature.
    static constexpr std::uint8_t phase(bool scalar_envelope, bool close_cohort) noexcept { return close_cohort ? 11 : scalar_envelope ? 10 : 9; }

    static std::size_t bound(std::size_t n, std::size_t cap) {
        if (n > cap) throw InvalidCapture("resident table exceeds an internal preallocation bound");
        return n;
    }
    static std::size_t profile_bound(std::size_t live, bool scalar_envelope, bool close_cohort) {
        if (close_cohort && (!scalar_envelope || live != 2))
            throw InvalidCapture("resident close cohort requires exactly two scalar invocation receipts");
        return bound(live, max_live);
    }
    static std::uint64_t incarnation(std::uint64_t run) {
        if (!run) throw InvalidCapture("resident table requires exact owning strict run identity");
        return run;
    }
    static bool valid_issue(const Issue& issue) noexcept {
        return issue.scope && issue.child != UINT64_MAX && issue.child > issue.parent &&
               issue.function != UINT32_MAX && issue.block != UINT32_MAX &&
               issue.target != UINT32_MAX && issue.arity <= 128;
    }
    static Operation issue_operation(const Issue& issue, std::optional<std::uint32_t> operand, bool close_cohort) noexcept {
        return {issue.parent, std::uint64_t{issue.function} << 32 | issue.block, issue.child, issue.scope,
                std::uint64_t{issue.target} << 32 | (operand ? *operand : std::uint64_t{issue.arity} << 1 | issue.joinable),
                issue.tick, Kind::spawn, phase(operand.has_value(), close_cohort)};
    }
    static Operation terminal_operation(const Issue& issue, const Terminal& terminal, bool scalar_envelope, bool close_cohort) noexcept {
        return {terminal.child, terminal.tick, issue.child, issue.scope, issue.parent, terminal.result,
                Kind::terminal, phase(scalar_envelope, close_cohort)};
    }
    static Operation channel_operation(const ResidentCloseEvent& e) noexcept {
        return {e.actor, e.tick, e.park, e.channel, e.waiter, e.value, Kind::shared,
                static_cast<std::uint8_t>(e.kind)};
    }
    static ResidentCloseEvent channel_row(const Operation& e) noexcept {
        return {static_cast<ResidentCloseEvent::Kind>(e.phase), e.task, e.site, e.object, e.input, e.occurrence, e.result};
    }
    static void verify_archive(const Capture& file, std::size_t limit, bool scalar_envelope, bool close_cohort) {
        std::array<std::optional<Operation>, max_live> outstanding{};
        const auto live = std::span(outstanding).first(limit);
        KnownScopes scope_owners{};
        std::size_t scopes_used = 0;
        std::uint64_t expected_child = 1, last_tick = 0, sibling_scope = 0;
        ResidentCloseCohort cohort;
        for (std::size_t index = 0; index < file.events.size(); ++index) {
            const auto& e = file.events[index].operation;
            if (close_cohort && e.kind == Kind::shared) {
                std::array<ResidentCloseEvent, 3> batch{channel_row(e)};
                const auto n = batch[0].kind == ResidentCloseEvent::Kind::Close ? 3u : 1u;
                if (n > file.events.size() - index) throw InvalidCapture("missing resident close suffix");
                for (unsigned i = 1; i < n; ++i) {
                    const auto& member = file.events[index + i].operation;
                    if (member.kind != Kind::shared) throw InvalidCapture("mixed resident close suffix");
                    batch[i] = channel_row(member);
                }
                if (!cohort.accepts(std::span(batch).first(n)) || e.site < last_tick)
                    throw InvalidCapture("invalid resident close transaction");
                if (batch[0].kind == ResidentCloseEvent::Kind::Park && std::ranges::none_of(live, [&](const auto& slot) {
                        return slot && slot->occurrence == batch[0].waiter && slot->object == batch[0].value;
                    })) throw InvalidCapture("resident close park lacks exact live child");
                cohort.published(std::span(batch).first(n));
                last_tick = e.site;
                index += n - 1;
                continue;
            }
            if (e.phase != phase(scalar_envelope, close_cohort)) throw InvalidCapture("resident table archive has a foreign protocol record");
            if (e.kind == Kind::spawn) {
                const Issue issue{e.task, e.object, e.occurrence, e.result,
                    static_cast<std::uint32_t>(e.site >> 32), static_cast<std::uint32_t>(e.site),
                    static_cast<std::uint32_t>(e.input >> 32), scalar_envelope ? 1u : static_cast<std::uint32_t>(e.input) >> 1,
                    scalar_envelope || (e.input & 1) != 0};
                const auto fit = std::ranges::find_if(live, [](const auto& slot) { return !slot; });
                const bool parent_live = !issue.parent || std::ranges::any_of(live, [&](const auto& slot) {
                    return slot && slot->occurrence == issue.parent;
                });
                if (scalar_envelope && (issue.parent || (sibling_scope && sibling_scope != issue.scope)))
                    throw InvalidCapture("resident scalar archive requires one root sibling scope");
                sibling_scope = issue.scope;
                if ((close_cohort && !cohort.channel) || !valid_issue(issue) || !parent_live || issue.child != expected_child ||
                    issue.tick < last_tick || fit == live.end() ||
                    !can_use_scope(scope_owners, scopes_used, issue.scope, issue.parent))
                    throw InvalidCapture("invalid or oversized resident table issue set");
                note_scope(scope_owners, scopes_used, issue.scope, issue.parent);
                *fit = e;
                ++expected_child;
                last_tick = issue.tick;
            } else if (e.kind == Kind::terminal) {
                const auto found = std::ranges::find_if(live, [&](const auto& slot) {
                    return slot && slot->occurrence == e.task;
                });
                if ((close_cohort && !cohort.closed) || found == live.end() || e.task != e.occurrence || e.object != (*found)->object ||
                    e.input != (*found)->task || e.site < last_tick || e.result > UINT32_MAX ||
                    std::ranges::any_of(live, [&](const auto& slot) { return slot && slot->task == e.task; }))
                    throw InvalidCapture("unmatched, misordered or malformed resident table terminal");
                found->reset();
                last_tick = e.site;
            } else {
                throw InvalidCapture("unsupported resident table event");
            }
        }
        if (file.outcome != 0 || (close_cohort && !cohort.closed) || expected_child == 1 || (scalar_envelope && expected_child != 3) ||
            std::ranges::any_of(live, [](const auto& slot) { return slot.has_value(); }))
            throw InvalidCapture("resident table archive cannot represent a complete run");
    }
    Slot& require(Lease lease) {
        if (lease.run != run_ || lease.slot >= limit_ || !slots_[lease.slot] || slots_[lease.slot]->lease != lease)
            refuse("resident table refused stale or foreign local lease");
        return *slots_[lease.slot];
    }
    Slot& validate_pending(Stage stage, Lease lease) {
        if (state_ != State::open || !pending_ || pending_->stage != stage || pending_->lease != lease)
            refuse("resident table publication has no matching preparation");
        return require(lease);
    }
    void commit(std::optional<Journal::Ticket>& credit) {
        if (journal_ && (!credit || !credit->commit([&]() noexcept { return pending_->operation; })))
            refuse("resident table lost a reserved row");
        credit.reset();
    }
    [[noreturn]] void refuse(const char* reason) {
        abandon();
        throw InvalidCapture(reason);
    }
    std::optional<Journal> journal_;
    std::unique_ptr<Gate> gate_;
    const std::size_t limit_;
    const std::uint64_t run_;
    const bool scalar_envelope_, close_cohort_;
    ResidentCloseCohort cohort_;
    std::array<ResidentCloseEvent, 3> channel_pending_{};
    std::array<std::optional<Journal::Ticket>, 3> channel_credits_;
    std::size_t channel_pending_count_ = 0;
    std::array<std::optional<Slot>, max_live> slots_{};
    KnownScopes scope_owners_{};
    std::size_t scopes_used_ = 0;
    std::optional<Journal::Ticket> issue_credit_;
    std::optional<Prepared> pending_;
    std::uint64_t next_child_ = 1, last_tick_ = 0;
    State state_ = State::open;
};

} // namespace neura::nvm::parallel_trace
