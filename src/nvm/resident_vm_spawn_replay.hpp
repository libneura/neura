#pragma once

#include "resident_receipt_table.hpp"
#include "resident_spawn_authority.hpp"
#include "nvr/format.hpp"
#include "util/sha256.hpp"

namespace neura::nvm {

// Concrete, SDK-fixture-only implementation. The runtime uses the private
// authority interface, so the conservative codec is not part of its ABI.
class ResidentVmSpawnReplay final : public ResidentSpawnAuthority {
public:
    enum class Stop { None, AfterSpawnGrant, AfterReturnPreparation, SubstituteSiblingClaim, StaleClaim };
    ResidentVmSpawnReplay(std::span<const std::uint8_t> binary, bool argument, std::size_t records,
                          Stop stop = Stop::None)
        : ResidentVmSpawnReplay(binary, old_arguments(argument), 1, records, stop, 1) {}
    ResidentVmSpawnReplay(std::span<const std::uint8_t> binary, bool argument, std::span<const std::uint8_t> archive)
        : ResidentVmSpawnReplay(binary, old_arguments(argument), 1, archive) {}
    ResidentVmSpawnReplay(std::span<const std::uint8_t> binary, std::vector<std::string> arguments,
                          std::size_t records, Stop stop = Stop::None, std::uint64_t stop_child = 2)
        : ResidentVmSpawnReplay(binary, std::move(arguments), 2, records, stop, stop_child) {}
    ResidentVmSpawnReplay(std::span<const std::uint8_t> binary, std::vector<std::string> arguments,
                          std::span<const std::uint8_t> archive)
        : ResidentVmSpawnReplay(binary, std::move(arguments), 2, archive) {}

    struct CloseCohort {};
    ResidentVmSpawnReplay(CloseCohort, std::span<const std::uint8_t> binary, std::size_t records)
        : ResidentVmSpawnReplay(binary, {}, 2, records, Stop::None, 1, true) {}
    ResidentVmSpawnReplay(CloseCohort, std::span<const std::uint8_t> binary, std::span<const std::uint8_t> archive)
        : ResidentVmSpawnReplay(binary, {}, 2, archive, true) {}

    const nvr::Image& image() const noexcept { return image_; }
    const parallel_trace::Manifest& manifest() const noexcept { return manifest_; }
    const std::optional<ResidentSpawnCut>& last_cut() const noexcept { return cut_; }
    std::uint64_t incarnation() const noexcept { return incarnation_; }
    std::vector<std::uint8_t> encode() const {
        if (!table_ || failed_) throw parallel_trace::InvalidCapture("resident VM replay has no sealed archive");
        return table_->encode();
    }

    void attach(const nvr::Image& image, std::span<const std::string> args) override {
        if (attached_ || failed_ || &image != &image_ || !std::ranges::equal(args, arguments_))
            fail("resident replay requires its owned image and exact input");
        attached_ = true;
    }
    std::uint32_t children() const noexcept override { return children_; }

    bool close_cohort() const noexcept override { return close_cohort_; }
    bool recording_cohort() const noexcept override { return close_cohort_ && !admitted_; }
    void prepare_channel(std::span<const ResidentCloseEvent> batch, ResidentSpawnCut cut) override {
        cut_ = cut;
        if (!table_ || !close_cohort_ || pending_) fail("not the resident close cohort owner");
        table_->prepare_channel(batch);
    }
    void publish_channel() override { table_->publish_channel(); }

    void start(std::uint64_t incarnation) override {
        if (!attached_ || failed_ || table_ || !incarnation) fail("invalid resident replay start");
        incarnation_ = incarnation;
        if (admitted_) table_.emplace(std::move(*admitted_), incarnation_);
        else table_.emplace(manifest_, records_, children_, incarnation_, children_ == 2, close_cohort_);
    }

    void prepare_spawn(std::uint64_t scope, std::uint64_t tick, std::uint32_t function,
                       std::uint32_t block, std::uint32_t target, std::uint32_t operand, ResidentSpawnCut cut) override {
        cut_ = cut;
        if (!table_ || pending_ || cut.next == 0 || cut.next > children_ || cut.submitted != cut.next ||
            cut.live != cut.child_scope + 1 || cut.owning_claim || cut.strict_parent_wait ||
            (scope_ && scope != scope_))
            fail("unexpected resident VM issue authority");
        if (children_ == 1 && operand != (arguments_.empty() ? 5u : 7u))
            fail("unsupported legacy fixture operand");
        const auto child = cut.next;
        leases_[child - 1] = table_->prepare_issue({0, scope, child, tick, function, block, target, 1, true},
            {0, scope, child, true, true}, children_ == 2 ? std::optional(operand) : std::nullopt);
        pending_ = child;
        scope_ = scope;
    }
    bool grant_native_issue() const noexcept override {
        return stop_ != Stop::AfterSpawnGrant || pending_ != stop_child_;
    }
    void publish_spawn(const ParallelWorkers::Task& accepted) override {
        table_->publish_issue(*leases_[pending_ - 1], accepted);
        pending_ = 0;
    }

    void prepare_return(std::uint64_t child, std::uint64_t tick, std::uint32_t result, ParallelWorkers& workers, unsigned worker,
                        const ParallelWorkers::Claim& claim, const std::optional<ParallelWorkers::Claim>& previous,
                        ResidentSpawnCut cut) override {
        cut_ = cut;
        if (child == 0 || child > children_ || pending_ || !leases_[child - 1] || cut.live < 2 ||
            cut.live != cut.child_scope + 1 || !cut.child_scope ||
            cut.owning_claim != child || cut.frame_count != 1 || cut.regions ||
            (children_ == 1 && (cut.parent_wait != 1 || !cut.strict_parent_wait)))
            fail("unexpected resident VM terminal authority");
        if (stop_ == Stop::SubstituteSiblingClaim && child == stop_child_) {
            const auto sibling = child == 1 ? 2u : 1u;
            if (!leases_[sibling - 1]) fail("missing sibling receipt for stale diagnostic");
            table_->prepare_terminal(*leases_[sibling - 1], {sibling, tick, result}, workers, worker, claim);
            throw std::logic_error("substituted receipt unexpectedly accepted");
        }
        if (stop_ == Stop::StaleClaim && child == stop_child_) {
            if (!previous || !claim.immediately_after(*previous))
                throw std::logic_error("stale diagnostic did not obtain an earlier tenure of the same child");
            table_->prepare_terminal(*leases_[child - 1], {child, tick, result}, workers, worker, *previous);
            throw std::logic_error("stale same-child claim unexpectedly accepted");
        }
        table_->prepare_terminal(*leases_[child - 1], {child, tick, result}, workers, worker, claim);
        pending_ = child;
        if (stop_ == Stop::AfterReturnPreparation && child == stop_child_) fail("abandoned authorized resident terminal");
    }
    void publish_return() override {
        table_->publish_terminal(*leases_[pending_ - 1], true); // Both actual terminal publications succeeded.
        leases_[pending_ - 1].reset();
        pending_ = 0;
    }

    void finish(std::uint32_t status) override {
        if (!table_ || pending_ || std::ranges::any_of(leases_, [](const auto& lease) { return lease.has_value(); })) fail("resident replay has undelivered authority");
        try { table_->finish(status); }
        catch (...) { abandon(); throw; }
    }
    void abandon() noexcept override {
        failed_ = true;
        if (table_) table_->abandon();
    }
    bool failed() const noexcept override { return failed_; }

private:
    using Table = parallel_trace::ResidentReceiptTable;
    ResidentVmSpawnReplay(std::span<const std::uint8_t> binary, std::vector<std::string> arguments,
                          std::uint32_t children, std::size_t records, Stop stop, std::uint64_t stop_child, bool close_cohort = false)
        : image_(load(binary, children, close_cohort)), arguments_(std::move(arguments)),
          manifest_(identity(binary, children, arguments_, close_cohort)), children_(children), records_(records),
          stop_(stop), stop_child_(stop_child), close_cohort_(close_cohort) {
        if (records_ > (close_cohort_ ? 10u : 2 * children_ + 2) || stop_child_ == 0 || stop_child_ > children_)
            fail("unsupported resident VM capture capacity or stop");
    }
    ResidentVmSpawnReplay(std::span<const std::uint8_t> binary, std::vector<std::string> arguments,
                          std::uint32_t children, std::span<const std::uint8_t> archive, bool close_cohort = false)
        : image_(load(binary, children, close_cohort)), arguments_(std::move(arguments)),
          manifest_(identity(binary, children, arguments_, close_cohort)), children_(children),
          records_(close_cohort ? 10u : 2 * children + 2),
          stop_(Stop::None), stop_child_(1), close_cohort_(close_cohort),
          admitted_(Table::admit_archive(archive, manifest_, records_, children_, children_ == 2, close_cohort_)) {}
    static std::vector<std::string> old_arguments(bool argument) {
        return argument ? std::vector<std::string>{"offset"} : std::vector<std::string>{};
    }
    static nvr::Image load(std::span<const std::uint8_t> bytes, std::uint32_t children, bool close_cohort) {
        if (bytes.size() > (1u << 20)) throw parallel_trace::InvalidCapture("oversized resident replay image");
        auto image = nvr::load(bytes);
        using S = nvr::SchedulerOp;
        unsigned spawn = 0, join = 0, open = 0, receive = 0, close = 0;
        for (const auto& fn : image.functions) for (const auto& block : fn.blocks) for (const auto& exit : block.exits) {
            if (exit.kind != nvr::ExitKind::Scheduler) continue;
            switch (exit.scheduler) {
            case S::Spawn: ++spawn; break;
            case S::Join: ++join; break;
            case S::ChannelOpen: if (close_cohort) { ++open; break; } [[fallthrough]];
            case S::ChannelReceive: if (close_cohort) { ++receive; break; } [[fallthrough]];
            case S::ChannelClose: if (close_cohort) { ++close; break; } [[fallthrough]];
            case S::Take:
                if (close_cohort) break; // Unreachable SDK Value arm; runtime refuses effect.
                [[fallthrough]];
            default:
                throw parallel_trace::InvalidCapture("unrepresented resident replay scheduler action");
            case S::ScopeEnter:
            case S::ScopeExit:
                if (exit.arguments.empty()) break;
                throw parallel_trace::InvalidCapture("resource-scoped resident replay operation");
            }
        }
        if ((close_cohort && (open != 1 || receive != 1 || close != 1)) ||
            spawn != children || join == 0 || join > children || !image.imports.empty() || !image.callbacks.empty() || image.native_library)
            throw parallel_trace::InvalidCapture("unsupported resident replay image");
        return image;
    }

    static parallel_trace::Manifest identity(std::span<const std::uint8_t> bytes, std::uint32_t children,
                                             const std::vector<std::string>& args, bool close_cohort) {
        util::Sha256 hash;
        if (children == 1) {
            hash.update("Resident VM spawn/i32 terminal protocol 1; W1 Tier0 JIT off q1 tasks2 steps100000 default heap/frame caps");
            hash.update(std::array{static_cast<std::uint8_t>(!args.empty())});
            if (!args.empty()) hash.update("offset");
        } else if (close_cohort) {
            if (!args.empty()) throw parallel_trace::InvalidCapture("resident close cohort is host-free with no arguments");
            hash.update("Resident close cohort protocol 3; FIFO q1 tasks3 steps100000 default budgets");
        } else {
            if (args.size() > 8) throw parallel_trace::InvalidCapture("too many resident replay arguments");
            hash.update("Resident VM sibling scalar envelope protocol 2; W1 Tier0 JIT off q1 tasks3 steps100000 default heap/frame/handle/stack caps");
            hash.update(std::array{static_cast<std::uint8_t>(args.size())});
            for (const auto& arg : args) {
                if (arg.size() > 127) throw parallel_trace::InvalidCapture("oversized resident replay argument");
                hash.update(std::array{static_cast<std::uint8_t>(arg.size())});
                hash.update(arg);
            }
        }
        hash.update(bytes);
        return hash.finish();
    }
    [[noreturn]] void fail(const char* reason) {
        abandon();
        throw parallel_trace::InvalidCapture(reason);
    }

    const nvr::Image image_;
    const std::vector<std::string> arguments_;
    const parallel_trace::Manifest manifest_;
    const std::uint32_t children_;
    const std::size_t records_;
    const Stop stop_;
    const std::uint64_t stop_child_;
    const bool close_cohort_;
    std::optional<Table::AdmittedArchive> admitted_;
    std::optional<Table> table_;
    std::array<std::optional<Table::Lease>, 2> leases_;
    std::optional<ResidentSpawnCut> cut_;
    std::uint64_t incarnation_ = 0, pending_ = 0, scope_ = 0;
    bool attached_ = false, failed_ = false;
};

} // namespace neura::nvm
