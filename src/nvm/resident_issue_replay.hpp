#pragma once

#include "parallel_trace.hpp"

namespace neura::nvm::parallel_trace {

// Private prepublication prerequisite for one ordinary Spawn and one known
// scalar terminal, owning the conservative Journal or Gate so no caller
// can seal an abandoned replay. No frame or dispatcher ownership. The
// caller supplies the checked live scheduler snapshot under the reference
// authority, not from an observer after publication.
class ResidentIssueReplay final {
public:
    struct Issue {
        std::uint64_t parent, scope, child, tick;
        std::uint32_t function, block, target, arity;
        bool joinable;
        bool operator==(const Issue&) const = default;
    };
    struct LiveIssue {
        std::uint64_t parent, owning_scope, next_child;
        bool owns_live_scope, capacity_checked;
    };
    struct Terminal {
        std::uint64_t child, tick;
        std::uint32_t result;
        bool operator==(const Terminal&) const = default;
    };

    explicit ResidentIssueReplay(Manifest manifest, std::size_t capacity)
        : journal_(std::in_place, manifest, bounded(capacity)) {}
    ResidentIssueReplay(std::span<const std::uint8_t> bytes, Manifest manifest, std::size_t capacity)
        : gate_(std::in_place, bytes, manifest, bounded(capacity)) {}
    ResidentIssueReplay(const ResidentIssueReplay&) = delete;
    ResidentIssueReplay& operator=(const ResidentIssueReplay&) = delete;
    ~ResidentIssueReplay() { abandon(); }

    // Reserves both positions before the caller may publish anything.
    // Replay validates the exact next issue before publication. A prepared
    // issue is never retried if scheduler publication subsequently fails.
    void prepare_issue(const Issue& issue, const LiveIssue& live) {
        if (stage_ != Stage::empty || !live.owns_live_scope || !live.capacity_checked ||
            !issue.scope || !issue.child || issue.child == UINT64_MAX || issue.child == issue.parent ||
            issue.parent != live.parent || issue.scope != live.owning_scope || issue.child != live.next_child ||
            issue.function == UINT32_MAX || issue.block == UINT32_MAX || issue.target == UINT32_MAX || issue.arity > 128)
            refuse("resident issue lacks exact live scope, identity or admitted capacity");

        const auto site = std::uint64_t{issue.function} << 32 | issue.block;
        const auto signature = std::uint64_t{issue.target} << 32 | std::uint64_t{issue.arity} << 1 | issue.joinable;
        prepared_ = {issue.parent, site, issue.child, issue.scope, signature, issue.tick, Kind::spawn, issue_phase};
        if (gate_) {
            if (gate_->commit(prepared_).status != GateStatus::committed)
                refuse("resident issue disagreed before publishing the strict task");
            const auto expected = gate_->inspect().expected;
            if (!expected || expected->kind != Kind::terminal || expected->phase != issue_phase ||
                expected->task != issue.child || expected->occurrence != issue.child ||
                expected->object != issue.scope || expected->site < issue.tick)
                refuse("resident issue lacks the exact expected terminal before publication");
        } else {
            auto start = journal_->reserve();
            auto terminal = journal_->reserve();
            if (!start || !terminal) refuse("resident issue lacks its issue and terminal credits");
            issue_credit_.emplace(std::move(*start));
            terminal_credit_.emplace(std::move(*terminal));
        }
        issued_ = issue;
        stage_ = Stage::issue_prepared;
    }

    // The real owner calls this after both VM and any strict mirror
    // accepted the already-authorized task. This cannot mint a new ID.
    void publish_issue(std::uint64_t accepted_child) {
        if (stage_ != Stage::issue_prepared || accepted_child != issued_.child)
            refuse("resident issue did not publish the authorized child");
        commit(issue_credit_);
        stage_ = Stage::issued;
    }

    void prepare_terminal(const Terminal& terminal, std::uint64_t live_child, bool exact_owner) {
        if (stage_ != Stage::issued || !exact_owner || terminal.child != issued_.child ||
            terminal.child != live_child || terminal.tick < issued_.tick)
            refuse("resident terminal is stale or has no exact live logical child");
        prepared_ = {terminal.child, terminal.tick, issued_.child, issued_.scope, issued_.parent,
                     terminal.result, Kind::terminal, issue_phase};
        if (gate_ && (gate_->commit(prepared_).status != GateStatus::committed || gate_->inspect().expected))
            refuse("resident terminal disagreed before strict completion");
        terminal_ = terminal;
        stage_ = Stage::terminal_prepared;
    }

    void publish_terminal(const Terminal& applied) {
        if (stage_ != Stage::terminal_prepared || applied != terminal_)
            refuse("resident terminal did not publish the authorized disposition");
        commit(terminal_credit_);
        stage_ = Stage::settled;
    }

    // Used by the fixture's only effect authority. A future VM adapter has
    // to call this only after the real run returns its verified normal outcome.
    void finish(std::uint32_t status) {
        if (stage_ != Stage::settled || status != 0)
            refuse("resident issue cannot seal an unresolved or failed run");
        if (gate_ ? gate_->finish(status).status != GateStatus::complete : !journal_->finish(status))
            refuse("resident issue archive did not close exactly");
        stage_ = Stage::finished;
    }

    void abandon() noexcept {
        if (stage_ == Stage::abandoned || stage_ == Stage::finished) return;
        stage_ = Stage::abandoned;
        if (journal_) journal_->mark_incomplete();
        issue_credit_.reset();
        terminal_credit_.reset();
    }

    [[nodiscard]] std::vector<std::uint8_t> encode() const {
        if (!journal_ || stage_ != Stage::finished) throw InvalidCapture("resident issue archive incomplete");
        return journal_->encode();
    }

private:
    static std::size_t bounded(std::size_t capacity) {
        if (capacity > 8) throw InvalidCapture("resident issue capacity exceeds its internal bound");
        return capacity;
    }
    enum class Stage { empty, issue_prepared, issued, terminal_prepared, settled, finished, abandoned };
    static constexpr std::uint8_t issue_phase = 8; // profile-specific; not an existing scheduler event
    void commit(std::optional<Journal::Ticket>& credit) {
        if (journal_ && (!credit || !credit->commit([&]() noexcept { return prepared_; })))
            refuse("resident publication lost its reserved credit");
        credit.reset();
    }
    [[noreturn]] void refuse(const char* reason) {
        abandon();
        throw InvalidCapture(reason);
    }

    std::optional<Journal> journal_;
    std::optional<Gate> gate_;
    std::optional<Journal::Ticket> issue_credit_, terminal_credit_;
    Operation prepared_{};
    Issue issued_{};
    Terminal terminal_{};
    Stage stage_ = Stage::empty;
};

} // namespace neura::nvm::parallel_trace
