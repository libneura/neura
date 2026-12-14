#pragma once

#include "machine.hpp"
#include "native_writer_provenance.hpp"
#include "nvm/parallel_trace.hpp"
#include "nvr/format.hpp"
#include "util/sha256.hpp"

#include <algorithm>

namespace neura::nvm::detail {

// Private host-free, normal-completion only. All recorded operations are
// assertions of values independently computed by the VM, never answers.
class PrivateWriterTimeline final : public WriterProvenanceProbe {
    using Trace = parallel_trace::Operation;
    using Cut = WriterCanonicalRow;
    using Kind = parallel_trace::Kind;
    static constexpr std::size_t event_limit = 24'000;

public:
    enum class Status { Open, Complete, Incomplete, Diverged };
    struct Refused final : parallel_trace::InvalidCapture {
        explicit Refused(Status why)
            : InvalidCapture(why == Status::Diverged ? "writer timeline divergence" : "writer timeline incomplete"),
              why(why) {}
        Status why;
    };

    PrivateWriterTimeline(std::span<const std::uint8_t> media, std::size_t limit = event_limit)
        : WriterProvenanceProbe(Mode::NativePregrant), image_(load(media)), manifest_(identify(media)),
          journal_(std::in_place, manifest_, checked(limit)) {}
    PrivateWriterTimeline(std::span<const std::uint8_t> media, std::span<const std::uint8_t> tape)
        : WriterProvenanceProbe(Mode::SerialOracle), image_(load(media)), manifest_(identify(media)),
          replay_(std::in_place, tape, manifest_, event_limit) {}

    std::unique_ptr<Execution> start() {
        if (status_ != Status::Open || attached_) fail(Status::Incomplete);
        if (!image_.transferable_layouts || !image_.imports.empty() || !image_.callbacks.empty() || image_.native_library)
            fail(Status::Incomplete);
        evidence_.writer_provenance = this;
        if (journal_) {
            evidence_.verify_native_stores = evidence_.verify_native_scalar_object_stores = true;
            evidence_.native_scalar_object_width = 3;
            evidence_.use_worker_writer_projection = evidence_.use_worker_writer_snapshot = true;
        }
        RunLimits limits;
        limits.tier = 0;
        limits.jit = jit::Mode::Off;
        limits.max_tasks = 8;
        limits.max_steps = 4096;
        limits.task_quantum = 1;
        limits.profile = true;
        limits.reference_pair_reservation = &evidence_;
        return std::make_unique<Execution>(image_, std::span<const std::string>{}, limits);
    }

    const nvr::Image& image() const noexcept { return image_; }
    const ReferencePairReservationEvidence& evidence() const noexcept { return evidence_; }
    std::optional<Cut> last_effect() const noexcept { return last_effect_; }
    std::size_t native_groups() const noexcept { return native_groups_; }
    std::size_t first_group() const noexcept { return first_group_; }
    std::size_t first_group_rows() const noexcept { return first_group_rows_; }
    std::size_t ordinary_blocks() const noexcept { return ordinary_blocks_; }
    std::size_t ordinary_field_effects() const noexcept { return ordinary_fields_; }
    std::size_t rows() const noexcept { return frontier_; }
    std::size_t cap_refusals() const noexcept { return cap_refusals_; }
    bool whole_timeline() const noexcept override { return true; }
    bool failed() const noexcept override { return status_ == Status::Incomplete || status_ == Status::Diverged; }
    std::vector<std::uint8_t> encode() const {
        if (!journal_ || status_ != Status::Complete) throw Refused(Status::Incomplete);
        return journal_->encode();
    }

    void begin(const nvr::Image& actual) override {
        if (&actual != &image_ || attached_) fail(Status::Incomplete);
        attached_ = true;
    }

    void choose(std::uint64_t task, std::uint64_t scope, std::uint64_t tick, std::uint64_t step,
                std::uint32_t function, std::uint32_t pc, std::size_t ready) override {
        const auto row = selected(task, scope, tick, step, function, pc, ready);
        publish(std::span(&row, 1));
    }

    void oracle_row(const Cut& row) override {
        if (row.step != blocks_ + 1) fail(Status::Incomplete);
        const auto exact = block(row);
        publish(exact);
        last_ = row;
        ++blocks_;
        ++ordinary_blocks_;
    }

    void oracle_effect(std::uint64_t step, Cut::Effect effect) override {
        if (!last_ || last_->step != step || last_->effect) fail(Status::Incomplete);
        last_->effect = effect;
        last_effect_ = last_;
        const auto group = field(*last_);
        publish(group);
        ++ordinary_fields_;
    }

    void operands(std::uint64_t step, std::span<const std::uint64_t> args) override {
        if (!last_ || last_->step != step || args.size() > 32) fail(Status::Incomplete);
        std::array<Trace, 16> exact{};
        for (std::size_t i = 0; i < args.size(); i += 2) {
            exact[i / 2] = {last_->task, site(last_->function, last_->pc), step,
                site(static_cast<std::uint32_t>(args.size()), static_cast<std::uint32_t>(i)),
                args[i], i + 1 < args.size() ? args[i + 1] : 0, Kind::shared, 250};
        }
        publish(std::span(exact).first((args.size() + 1) / 2));
    }

    void global_before(std::uint64_t step, std::uint32_t index, std::uint32_t type, bool initialized,
                       std::uint64_t before, std::uint64_t after) override {
        if (!last_ || last_->step != step) fail(Status::Incomplete);
        const auto pc = site(last_->function, last_->pc);
        const std::array exact{
            Trace{last_->task, pc, step, index, type, initialized, Kind::shared, 251},
            Trace{last_->task, pc, step, index, before, after, Kind::shared, 252},
        };
        publish(exact);
    }

    bool pregrant(std::span<const Cut> rows, std::size_t ready) noexcept override {
        if (!journal_ || !ready || status_ != Status::Open || pending_.size || ticket_) return false;
        // Only one witnessed 3-lane group is required. Any subsequent
        // eligible cohorts fall through the exact ordinary cuts.
        if (native_groups_) return false;
        std::uint64_t last_tick = 0;
        unsigned turns = 0;
        for (std::size_t i = 0; i < rows.size(); ++i) {
            const auto& row = rows[i];
            if (row.step != blocks_ + i + 1) { pending_ = {}; return false; }
            if (row.tick != last_tick) {
                ++turns;
                last_tick = row.tick;
                if (!pending_.push(selected(row.task, row.scope, row.tick, row.step - 1, row.function, row.pc, ready))) {
                    pending_ = {}; return false;
                }
            }
            for (const auto& op : block(row)) if (!pending_.push(op)) { pending_ = {}; return false; }
            if (row.effect) for (const auto& op : field(row))
                if (!pending_.push(op)) { pending_ = {}; return false; }
        }
        if (turns != 3) { pending_ = {}; return false; }
        try {
            auto reserved = journal_->reserve_shared_batch(pending_.size);
            if (reserved) {
                ticket_.emplace(std::move(*reserved));
                pending_.blocks = rows.size();
                return true;
            }
        } catch (...) {
            // This is still Open: there is no journal publication or effect.
        }
        pending_ = {};
        ++cap_refusals_;
        status_ = Status::Incomplete;
        return false; // The VM must drain the already armed cohort, then raise the refusal.
    }

    bool publish_sealed() noexcept override {
        if (!ticket_ || !pending_.size || status_ != Status::Open) return false;
        try {
            if (!ticket_->commit(std::span(pending_.events).first(pending_.size))) {
                status_ = Status::Incomplete;
                return false;
            }
        } catch (...) {
            status_ = Status::Incomplete;
            return false; // Journal leaf commit can throw only before publishing rows.
        }
        first_group_ = frontier_;
        first_group_rows_ = pending_.size;
        frontier_ += pending_.size;
        blocks_ += pending_.blocks;
        ++native_groups_;
        return true; // No fallible action between this return and indivisible hardware authorization.
    }

    void settled(bool granted) noexcept override {
        if (granted && !native_groups_) std::terminate();
        ticket_.reset();
        pending_ = {};
    }

    void finish(bool complete, std::uint32_t code, std::uint64_t steps, std::uint64_t ticks,
                std::uint64_t collections, std::uint64_t heap_peak) override {
        if (!complete) { abandon(); return; }
        if (steps != blocks_ || (journal_ && native_groups_ != 1)) fail(Status::Incomplete);
        const Trace terminal{0, ticks, steps, collections, heap_peak, code, Kind::shared, 253};
        publish(std::span(&terminal, 1));
        if (journal_ ? !journal_->finish(code) : replay_->finish(code).status != parallel_trace::GateStatus::complete)
            fail(journal_ ? Status::Incomplete : Status::Diverged);
        status_ = Status::Complete;
    }

    void invalidate() override { fail(Status::Incomplete); }
    void abandon() noexcept override {
        if (status_ == Status::Open) status_ = Status::Incomplete;
        pending_ = {};
        ticket_.reset();
        if (journal_) journal_->mark_incomplete();
    }

private:
    static std::size_t checked(std::size_t limit) {
        if (limit > event_limit) throw Refused(Status::Incomplete);
        return limit;
    }
    static nvr::Image load(std::span<const std::uint8_t> media) {
        if (media.size() > (2U << 20)) throw Refused(Status::Incomplete);
        return nvr::load(media);
    }
    static parallel_trace::Manifest identify(std::span<const std::uint8_t> media) {
        util::Sha256 hash;
        hash.update("private-writer-whole-timeline-1; host-free; q1 Reference; tier0; no jit; steps4096; tasks8; empty argv; normal terminal");
        hash.update(media);
        return hash.finish();
    }
    static std::uint64_t site(std::uint32_t function, std::uint32_t pc) noexcept {
        return (std::uint64_t(function) << 32) | pc;
    }
    static Trace selected(std::uint64_t task, std::uint64_t scope, std::uint64_t tick, std::uint64_t step,
                          std::uint32_t function, std::uint32_t pc, std::size_t ready) noexcept {
        return {task, site(function, pc), tick, scope, step, ready, Kind::shared, 244};
    }
    static std::array<Trace, 2> block(const Cut& row) noexcept {
        const auto pc = site(row.function, row.pc);
        return {{
            {row.task, pc, row.step, site(row.graph, row.selected), row.wires.words[0], row.wires.words[1], Kind::shared, 245},
            {row.task, pc, row.step, site(row.wires.count, row.resume), row.wires.words[2], row.wires.words[3], Kind::shared, 246},
        }};
    }
    static std::array<Trace, 2> field(const Cut& row) noexcept {
        const auto pc = site(row.function, row.pc);
        const auto& effect = *row.effect;
        const auto role = static_cast<std::uint8_t>(effect.kind == Cut::Effect::Kind::Read ? 247 : 248);
        return {{
            {row.task, pc, row.step, effect.logical_handle, site(effect.layout, effect.field),
                (std::uint64_t(effect.type) << 1) | effect.initialized, Kind::shared, role},
            {row.task, pc, row.step, effect.logical_handle, effect.old_word, effect.new_word, Kind::shared, 249},
        }};
    }

    void publish(std::span<const Trace> rows) {
        if (!attached_ || status_ != Status::Open) fail(Status::Incomplete);
        if (journal_) {
            auto ticket = journal_->reserve_shared_batch(rows.size());
            if (!ticket || !ticket->commit(rows)) fail(Status::Incomplete);
        } else if (replay_->commit_shared_batch(rows).status != parallel_trace::GateStatus::committed) {
            fail(Status::Diverged);
        }
        frontier_ += rows.size();
    }
    [[noreturn]] void fail(Status status) {
        status_ = status;
        abandon();
        throw Refused(status);
    }

    struct Packet {
        std::array<Trace, parallel_trace::Journal::max_shared_batch> events{};
        std::size_t size = 0, blocks = 0;
        bool push(Trace value) noexcept {
            if (size == events.size()) return false;
            events[size++] = value;
            return true;
        }
    };
    const nvr::Image image_;
    const parallel_trace::Manifest manifest_;
    std::optional<parallel_trace::Journal> journal_;
    std::optional<parallel_trace::Gate> replay_;
    std::optional<parallel_trace::Journal::SharedBatch> ticket_;
    ReferencePairReservationEvidence evidence_;
    Packet pending_;
    std::optional<Cut> last_, last_effect_;
    Status status_ = Status::Open;
    bool attached_ = false;
    std::size_t blocks_ = 0, frontier_ = 0, native_groups_ = 0, first_group_ = 0, first_group_rows_ = 0;
    std::size_t ordinary_blocks_ = 0, ordinary_fields_ = 0, cap_refusals_ = 0;
};

} // namespace neura::nvm::detail
