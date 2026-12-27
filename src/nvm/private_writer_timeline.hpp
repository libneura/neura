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
    enum class WavePolicy { SingleV1, NonadjacentPairV2, WidthFourDistinctReadyV3 };
    struct NativeGroup {
        std::size_t first, rows, ordinary_blocks_before;
        std::uint64_t first_step, last_step;
        std::size_t ready;
        bool operator==(const NativeGroup&) const = default;
    };
    struct Refused final : parallel_trace::InvalidCapture {
        explicit Refused(Status why)
            : InvalidCapture(why == Status::Diverged ? "writer timeline divergence" : "writer timeline incomplete"),
              why(why) {}
        Status why;
    };

    PrivateWriterTimeline(std::span<const std::uint8_t> media, std::size_t limit = event_limit,
                          WavePolicy policy = WavePolicy::SingleV1)
        : WriterProvenanceProbe(Mode::NativePregrant), image_(load(media)), policy_(policy),
          manifest_(identify(media, policy)), journal_(std::in_place, manifest_, checked(limit)) {}
    PrivateWriterTimeline(std::span<const std::uint8_t> media, std::span<const std::uint8_t> tape,
                          WavePolicy policy = WavePolicy::SingleV1)
        : WriterProvenanceProbe(Mode::SerialOracle), image_(load(media)), policy_(policy),
          manifest_(identify(media, policy)), replay_(std::in_place, tape, manifest_, event_limit) {}

    std::unique_ptr<Execution> start() {
        if (status_ != Status::Open || attached_) fail(Status::Incomplete);
        if (!image_.transferable_layouts || !image_.imports.empty() || !image_.callbacks.empty() || image_.native_library)
            fail(Status::Incomplete);
        evidence_.writer_provenance = this;
        if (journal_) {
            evidence_.verify_native_stores = evidence_.verify_native_scalar_object_stores = true;
            evidence_.native_scalar_object_width = cohort_width();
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
    std::size_t first_group() const noexcept { return groups_[0].first; }
    std::size_t first_group_rows() const noexcept { return groups_[0].rows; }
    std::span<const NativeGroup> groups() const noexcept { return std::span(groups_).first(native_groups_); }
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
        if (replay_ && uses_markers()) {
            replay_close_if_present();
            if (replay_marker(254)) {
                if (replay_wave_ || verified_replay_groups_ == required_groups() || !task || ready < cohort_width() ||
                    (verified_replay_groups_ && (step <= replay_last_end_ ||
                     (distinct_ready() && ready == replay_last_ready_)))) fail(Status::Diverged);
                const auto marker = begin_marker(row, verified_replay_groups_);
                publish(std::span(&marker, 1));
                replay_wave_.emplace();
                replay_wave_->start_step = step + 1;
                replay_wave_->ready = ready;
            }
            if (replay_wave_) {
                auto& wave = *replay_wave_;
                if (wave.turns == cohort_width() || !task || ready != wave.ready ||
                    (wave.turns && (tick != wave.tick + 1 || !last_ || !last_->poll || !wave.read || !wave.wrote)) ||
                    std::find(wave.tasks.begin(), wave.tasks.begin() + wave.turns, task) != wave.tasks.begin() + wave.turns)
                    fail(Status::Diverged);
                wave.tasks[wave.turns++] = task;
                wave.tick = tick;
                wave.read.reset();
                wave.wrote = false;
                wave.turn_blocks = 0;
            }
        }
        publish(std::span(&row, 1));
    }

    void oracle_row(const Cut& row) override {
        if (row.step != blocks_ + 1) fail(Status::Incomplete);
        if (replay_wave_) {
            auto& wave = *replay_wave_;
            const auto& exit = image_.functions[row.function].blocks[row.pc].exits[row.selected];
            if (!wave.turns || wave.tasks[wave.turns - 1] != row.task || wave.tick != row.tick ||
                ++wave.turn_blocks > 8 ||
                (exit.kind != nvr::ExitKind::Continue && !(exit.kind == nvr::ExitKind::State &&
                 (exit.operation == nvr::StateOp::ReadField || exit.operation == nvr::StateOp::WriteField))) ||
                (row.poll && (!wave.read || !wave.wrote)))
                fail(Status::Diverged);
        }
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
        if (replay_wave_) {
            auto& wave = *replay_wave_;
            if (!effect.initialized || image_.types[effect.type] != nvr::Type{nvr::TypeKind::Signed, 32})
                fail(Status::Diverged);
            if (effect.kind == Cut::Effect::Kind::Read) {
                if (wave.read || wave.wrote) fail(Status::Diverged);
                wave.read = effect;
            } else {
                if (!wave.read || wave.wrote || wave.read->logical_handle != effect.logical_handle ||
                    wave.read->layout != effect.layout || wave.read->field != effect.field ||
                    wave.read->old_word != effect.old_word)
                    fail(Status::Diverged);
                wave.wrote = true;
            }
        }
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
        if (native_groups_ == required_groups()) return false;
        // Do not join consecutive native opportunities into a nominal
        // second cut: at least one genuine charged ordinary block must
        // independently retire between the two physical publications.
        if (native_groups_) {
            const auto& previous = groups_[native_groups_ - 1];
            if (ordinary_blocks_ <= previous.ordinary_blocks_before ||
                (distinct_ready() && ready == previous.ready)) return false;
        }
        if (rows.empty()) return false;
        const auto marked = uses_markers();
        if (marked) {
            const auto& head = rows.front();
            const auto choice = selected(head.task, head.scope, head.tick, head.step - 1, head.function, head.pc, ready);
            if (!pending_.push(begin_marker(choice, native_groups_))) std::terminate();
        }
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
        if (turns != cohort_width() || (marked && !pending_.push(end_marker(rows.back(), native_groups_, rows.size())))) {
            pending_ = {};
            return false;
        }
        try {
            auto reserved = journal_->reserve_shared_batch(pending_.size);
            if (reserved) {
                ticket_.emplace(std::move(*reserved));
                pending_.blocks = rows.size();
                pending_.identity = {frontier_, pending_.size, ordinary_blocks_, rows.front().step, rows.back().step, ready};
                pending_.prior_groups = native_groups_;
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
        if (!ticket_ || !pending_.size || status_ != Status::Open ||
            pending_.prior_groups != native_groups_ || native_groups_ >= required_groups() ||
            pending_.identity.first != frontier_ || pending_.identity.ordinary_blocks_before != ordinary_blocks_ ||
            pending_.identity.first_step != blocks_ + 1 || pending_.identity.last_step != blocks_ + pending_.blocks) {
            status_ = Status::Incomplete;
            return false;
        }
        try {
            if (!ticket_->commit(std::span(pending_.events).first(pending_.size))) {
                status_ = Status::Incomplete;
                return false;
            }
        } catch (...) {
            status_ = Status::Incomplete;
            return false; // Journal leaf commit can throw only before publishing rows.
        }
        groups_[native_groups_++] = pending_.identity;
        frontier_ += pending_.size;
        blocks_ += pending_.blocks;
        return true; // No fallible action between this return and indivisible hardware authorization.
    }

    void settled(bool granted) noexcept override {
        if (granted && (native_groups_ != pending_.prior_groups + 1 ||
            groups_[native_groups_ - 1] != pending_.identity)) std::terminate();
        ticket_.reset();
        pending_ = {};
    }

    void finish(bool complete, std::uint32_t code, std::uint64_t steps, std::uint64_t ticks,
                std::uint64_t collections, std::uint64_t heap_peak) override {
        if (!complete) { abandon(); return; }
        if (steps != blocks_ || (journal_ && native_groups_ != required_groups())) fail(Status::Incomplete);
        if (replay_ && uses_markers()) {
            replay_close_if_present();
            if (replay_wave_ || verified_replay_groups_ != required_groups()) fail(Status::Diverged);
        }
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
    bool uses_markers() const noexcept { return policy_ != WavePolicy::SingleV1; }
    bool distinct_ready() const noexcept { return policy_ == WavePolicy::WidthFourDistinctReadyV3; }
    unsigned cohort_width() const noexcept { return distinct_ready() ? 4 : 3; }
    std::size_t required_groups() const noexcept { return policy_ == WavePolicy::SingleV1 ? 1 : 2; }
    static parallel_trace::Manifest identify(std::span<const std::uint8_t> media, WavePolicy policy) {
        util::Sha256 hash;
        switch (policy) {
        case WavePolicy::SingleV1:
            hash.update("private-writer-whole-timeline-1; host-free; q1 Reference; tier0; no jit; steps4096; tasks8; empty argv; normal terminal");
            break;
        case WavePolicy::NonadjacentPairV2:
            hash.update("private-writer-whole-timeline-2; exactly two W3 waves separated by ordinary retirement; host-free; q1 Reference; tier0; no jit; steps4096; tasks8; empty argv; normal terminal");
            break;
        case WavePolicy::WidthFourDistinctReadyV3:
            hash.update("private-writer-whole-timeline-3; exactly two W4 waves with different ready counts separated by ordinary retirement; host-free; q1 Reference; tier0; no jit; steps4096; tasks8; empty argv; normal terminal");
            break;
        default: throw Refused(Status::Incomplete);
        }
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
    static Trace begin_marker(const Trace& selection, std::size_t ordinal) noexcept {
        return {selection.task, selection.site, selection.occurrence, ordinal,
            selection.input, selection.result, Kind::shared, 254};
    }
    static Trace end_marker(const Cut& row, std::size_t ordinal, std::size_t blocks) noexcept {
        return {row.task, site(row.function, row.pc), row.tick, ordinal, row.step, blocks, Kind::shared, 255};
    }
    bool replay_marker(std::uint8_t phase) const {
        const auto next = replay_->inspect();
        return next.status == parallel_trace::GateStatus::ready && next.expected &&
            next.expected->kind == Kind::shared && next.expected->phase == phase;
    }
    void replay_close_if_present() {
        if (!replay_marker(255)) return;
        if (!replay_wave_ || !last_ || !last_->poll || replay_wave_->turns != cohort_width() ||
            !replay_wave_->read || !replay_wave_->wrote || replay_wave_->start_step > last_->step ||
            verified_replay_groups_ >= required_groups()) fail(Status::Diverged);
        const auto end = end_marker(*last_, verified_replay_groups_, last_->step - replay_wave_->start_step + 1);
        publish(std::span(&end, 1));
        replay_last_end_ = last_->step;
        replay_last_ready_ = replay_wave_->ready;
        ++verified_replay_groups_;
        replay_wave_.reset();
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
        std::size_t size = 0, blocks = 0, prior_groups = 0;
        NativeGroup identity{};
        bool push(Trace value) noexcept {
            if (size == events.size()) return false;
            events[size++] = value;
            return true;
        }
    };
    const nvr::Image image_;
    const WavePolicy policy_;
    const parallel_trace::Manifest manifest_;
    std::optional<parallel_trace::Journal> journal_;
    std::optional<parallel_trace::Gate> replay_;
    std::optional<parallel_trace::Journal::SharedBatch> ticket_;
    ReferencePairReservationEvidence evidence_;
    Packet pending_;
    struct ReplayWave {
        // Clang needs it: the initializers below are not complete before the outer class is.
        ReplayWave() {}

        std::array<std::uint64_t, 4> tasks{};
        std::uint64_t start_step = 0, tick = 0;
        unsigned turns = 0, turn_blocks = 0;
        std::size_t ready = 0;
        std::optional<Cut::Effect> read;
        bool wrote = false;
    };
    std::optional<ReplayWave> replay_wave_;
    std::size_t verified_replay_groups_ = 0;
    std::uint64_t replay_last_end_ = 0;
    std::size_t replay_last_ready_ = 0;
    std::optional<Cut> last_, last_effect_;
    Status status_ = Status::Open;
    bool attached_ = false;
    std::array<NativeGroup, 2> groups_{};
    std::size_t blocks_ = 0, frontier_ = 0, native_groups_ = 0;
    std::size_t ordinary_blocks_ = 0, ordinary_fields_ = 0, cap_refusals_ = 0;
};

} // namespace neura::nvm::detail
