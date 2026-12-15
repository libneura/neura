#include "nvm/parallel_trace_v5.hpp"

#include "nvr/format.hpp"
#include "util/sha256.hpp"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <limits>
#include <sstream>
#include <stdexcept>

namespace neura::nvm {

namespace {

constexpr std::array<char, 4> kTagManifest = {'M', 'N', 'F', 'T'};
constexpr std::array<char, 4> kTagEvent = {'E', 'V', 'N', 'T'};
constexpr std::array<char, 4> kTagRepeat = {'R', 'P', 'T', '5'};
// Bound expansion independently of the producer's trace budget. Longer
// recordings continue with ordinary EVNT frames after this prefix.
constexpr auto kPackingLimit = ParallelTraceRecorder::kPackingLimit;
constexpr std::array<char, 4> kTagChunkHash = {'C', 'H', 'N', 'K'};
constexpr std::array<char, 4> kTagFooter = {'F', 'O', 'O', 'T'};

constexpr std::size_t kMaxValueDecodeDepth = 128;

void write_u8(std::vector<std::uint8_t>& out, std::uint8_t v) {
    out.push_back(v);
}

void write_u32(std::vector<std::uint8_t>& out, std::uint32_t v) {
    for (int i = 0; i < 4; ++i) {
        out.push_back(static_cast<std::uint8_t>((v >> (i * 8)) & 0xFFU));
    }
}

void write_u64(std::vector<std::uint8_t>& out, std::uint64_t v) {
    for (int i = 0; i < 8; ++i) {
        out.push_back(static_cast<std::uint8_t>((v >> (i * 8)) & 0xFFU));
    }
}

void write_i64(std::vector<std::uint8_t>& out, std::int64_t v) {
    write_u64(out, static_cast<std::uint64_t>(v));
}

void write_bytes(std::vector<std::uint8_t>& out, std::span<const std::uint8_t> data) {
    if (data.size() > 64ULL * 1024 * 1024) throw std::length_error("Trace v5 event exceeds 64 MiB");
    write_u32(out, static_cast<std::uint32_t>(data.size()));
    out.insert(out.end(), data.begin(), data.end());
}

void write_str(std::vector<std::uint8_t>& out, std::string_view s) {
    if (s.size() > 16ULL * 1024 * 1024) throw std::length_error("Trace v5 text exceeds 16 MiB");
    write_u32(out, static_cast<std::uint32_t>(s.size()));
    const auto* ptr = reinterpret_cast<const std::uint8_t*>(s.data());
    out.insert(out.end(), ptr, ptr + s.size());
}

bool read_u8(std::span<const std::uint8_t>& cur, std::uint8_t& out) noexcept {
    if (cur.empty()) return false;
    out = cur[0];
    cur = cur.subspan(1);
    return true;
}

bool read_u32(std::span<const std::uint8_t>& cur, std::uint32_t& out) noexcept {
    if (cur.size() < 4) return false;
    out = 0;
    for (int i = 0; i < 4; ++i) {
        out |= static_cast<std::uint32_t>(cur[i]) << (i * 8);
    }
    cur = cur.subspan(4);
    return true;
}

bool read_u64(std::span<const std::uint8_t>& cur, std::uint64_t& out) noexcept {
    if (cur.size() < 8) return false;
    out = 0;
    for (int i = 0; i < 8; ++i) {
        out |= static_cast<std::uint64_t>(cur[i]) << (i * 8);
    }
    cur = cur.subspan(8);
    return true;
}

bool read_i64(std::span<const std::uint8_t>& cur, std::int64_t& out) noexcept {
    std::uint64_t bits = 0;
    if (!read_u64(cur, bits)) return false;
    out = static_cast<std::int64_t>(bits);
    return true;
}

bool read_bytes(std::span<const std::uint8_t>& cur, std::vector<std::uint8_t>& out, std::size_t max_len = 64ULL * 1024ULL * 1024ULL) {
    std::uint32_t len = 0;
    if (!read_u32(cur, len) || len > max_len || cur.size() < len) return false;
    out.assign(cur.begin(), cur.begin() + len);
    cur = cur.subspan(len);
    return true;
}

bool read_str(std::span<const std::uint8_t>& cur, std::string& out, std::size_t max_len = 16ULL * 1024ULL * 1024ULL) {
    std::uint32_t len = 0;
    if (!read_u32(cur, len) || len > max_len || cur.size() < len) return false;
    out.assign(reinterpret_cast<const char*>(cur.data()), len);
    cur = cur.subspan(len);
    return true;
}

void hash_u32(util::Sha256& h, std::uint32_t v) {
    std::array<std::uint8_t, 4> buf{};
    for (int i = 0; i < 4; ++i) buf[i] = static_cast<std::uint8_t>((v >> (i * 8)) & 0xFFU);
    h.update(buf);
}

void hash_str(util::Sha256& h, std::string_view s) {
    hash_u32(h, static_cast<std::uint32_t>(s.size()));
    h.update(s);
}

void encode_event_raw(std::vector<std::uint8_t>& out, const ParallelTraceEvent& ev) {
    out.insert(out.end(), kTagEvent.begin(), kTagEvent.end());
    write_u64(out, ev.commit_seq);
    write_u8(out, static_cast<std::uint8_t>(ev.kind));
    write_u64(out, ev.task_canonical);
    write_u64(out, ev.related_task_canonical);
    write_u64(out, ev.object_id);
    write_i64(out, ev.value_i64);
    write_u64(out, ev.value_u64);
    write_u32(out, ev.worker_id);
    write_bytes(out, ev.payload);
}

bool decode_event_body(std::span<const std::uint8_t>& cur, ParallelTraceEvent& ev) {
    std::uint8_t kind_byte = 0;
    if (!read_u64(cur, ev.commit_seq)) return false;
    if (!read_u8(cur, kind_byte)) return false;
    ev.kind = static_cast<ParallelEventKind>(kind_byte);
    if (!read_u64(cur, ev.task_canonical)) return false;
    if (!read_u64(cur, ev.related_task_canonical)) return false;
    if (!read_u64(cur, ev.object_id)) return false;
    if (!read_i64(cur, ev.value_i64)) return false;
    if (!read_u64(cur, ev.value_u64)) return false;
    if (!read_u32(cur, ev.worker_id)) return false;
    if (!read_bytes(cur, ev.payload)) return false;
    return true;
}

bool repeatable(const ParallelTraceEvent& event) {
    return event.payload.empty() && (event.kind == ParallelEventKind::TaskDispatch ||
        event.kind == ParallelEventKind::TaskPark || event.kind == ParallelEventKind::ChannelTransfer);
}

bool expand_repeat(std::vector<ParallelTraceEvent>& events, std::uint32_t distance, std::uint32_t delta) {
    if (!distance || distance > events.size() || events.size() >= kPackingLimit) return false;
    const auto& source = events[events.size() - distance];
    if (!repeatable(source) || source.value_u64 > UINT64_MAX - delta) return false;
    events.push_back({events.size() + 1, source.kind, source.task_canonical, source.related_task_canonical,
                      source.object_id, source.value_i64, source.value_u64 + delta, source.worker_id, {}});
    return true;
}

void encode_host_value_into(std::vector<std::uint8_t>& out, const HostValue& value, std::size_t depth = 0) {
    if (depth > kMaxValueDecodeDepth || value.elements.size() > 1'000'000U)
        throw std::length_error("Trace v5 host value exceeds shape limits");
    if (!value.elements.empty()) {
        write_u8(out, 2);
        write_u32(out, static_cast<std::uint32_t>(value.elements.size()));
        for (const auto& elem : value.elements) {
            encode_host_value_into(out, elem, depth + 1);
        }
    } else if (!value.bytes.empty()) {
        write_u8(out, 1);
        write_str(out, value.bytes);
    } else {
        write_u8(out, 0);
        write_u64(out, value.bits);
    }
    if (out.size() > 64ULL * 1024 * 1024) throw std::length_error("Trace v5 host value exceeds 64 MiB");
}

} // namespace

std::string_view to_string(ParallelEventKind kind) noexcept {
    switch (kind) {
    case ParallelEventKind::TaskSpawn: return "TaskSpawn";
    case ParallelEventKind::TaskDispatch: return "TaskDispatch";
    case ParallelEventKind::TaskPark: return "TaskPark";
    case ParallelEventKind::TaskWake: return "TaskWake";
    case ParallelEventKind::TaskComplete: return "TaskComplete";
    case ParallelEventKind::ScopeCancel: return "ScopeCancel";
    case ParallelEventKind::ChannelTransfer: return "ChannelTransfer";
    case ParallelEventKind::SelectChoice: return "SelectChoice";
    case ParallelEventKind::GuardAcquire: return "GuardAcquire";
    case ParallelEventKind::TimerFire: return "TimerFire";
    case ParallelEventKind::HostSubmit: return "HostSubmit";
    case ParallelEventKind::HostComplete: return "HostComplete";
    case ParallelEventKind::ClockRead: return "ClockRead";
    case ParallelEventKind::RandomSample: return "RandomSample";
    case ParallelEventKind::ParallelMapDecision: return "ParallelMapDecision";
    case ParallelEventKind::RunResultHeader: return "RunResultHeader";
    case ParallelEventKind::RunConfig: return "RunConfig";
    case ParallelEventKind::WorkerSteal: return "WorkerSteal";
    case ParallelEventKind::GcSafepoint: return "GcSafepoint";
    case ParallelEventKind::MetricMarker: return "MetricMarker";
    }
    return "Unknown";
}

bool is_trace_v5(std::span<const std::uint8_t> bytes) noexcept {
    if (bytes.size() < kTraceV5Magic.size()) {
        return false;
    }
    return std::memcmp(bytes.data(), kTraceV5Magic.data(), kTraceV5Magic.size()) == 0;
}

bool is_trace_v5_text(std::string_view bytes) noexcept {
    return is_trace_v5(std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size()));
}

std::array<std::uint8_t, 32> compute_image_digest(const nvr::Image& image) {
    const auto encoded = nvr::encode(image);
    util::Sha256 h;
    hash_str(h, "neura-image-digest-v5");
    h.update(encoded);
    return h.finish();
}

std::vector<std::uint8_t> encode_host_value(const HostValue& value) {
    std::vector<std::uint8_t> out;
    encode_host_value_into(out, value);
    return out;
}

bool decode_host_value(std::span<const std::uint8_t>& cursor, HostValue& out, std::size_t depth) {
    if (depth > kMaxValueDecodeDepth) {
        return false;
    }
    std::uint8_t tag = 0;
    if (!read_u8(cursor, tag)) {
        return false;
    }
    out = HostValue{};
    if (tag == 0) {
        return read_u64(cursor, out.bits);
    }
    if (tag == 1) {
        return read_str(cursor, out.bytes);
    }
    if (tag == 2) {
        std::uint32_t count = 0;
        if (!read_u32(cursor, count) || count > 1'000'000U) {
            return false;
        }
        // Even an empty text/list needs a tag and a 32-bit length.
        // Commit one child at a time, only after its bytes have parsed.
        if (count > cursor.size() / 5) return false;
        for (std::uint32_t i = 0; i < count; ++i) {
            HostValue child;
            if (!decode_host_value(cursor, child, depth + 1)) return false;
            out.elements.push_back(std::move(child));
        }
        return true;
    }
    return false;
}

std::vector<std::uint8_t> encode_host_completion(const HostCompletion& completion) {
    std::vector<std::uint8_t> out;
    if (completion.exit_status) {
        write_u8(out, 2);
        write_i64(out, static_cast<std::int64_t>(*completion.exit_status));
    } else {
        write_u8(out, completion.success ? 1 : 0);
        encode_host_value_into(out, completion.value);
    }
    return out;
}

bool decode_host_completion(std::span<const std::uint8_t> bytes, HostCompletion& out) {
    std::span<const std::uint8_t> cur = bytes;
    std::uint8_t mode = 0;
    if (!read_u8(cur, mode)) {
        return false;
    }
    out = HostCompletion{};
    if (mode == 2) {
        std::int64_t status = 0;
        if (!read_i64(cur, status) || !cur.empty()) {
            return false;
        }
        using ExitT = typename decltype(out.exit_status)::value_type;
        out.exit_status = static_cast<ExitT>(status);
        out.success = false;
        return true;
    }
    if (mode == 0 || mode == 1) {
        out.success = (mode == 1);
        if (!decode_host_value(cur, out.value) || !cur.empty()) {
            return false;
        }
        return true;
    }
    return false;
}

std::vector<std::uint8_t> encode_host_arguments(std::span<const HostValue> args) {
    std::vector<std::uint8_t> out;
    if (args.size() > 65536) throw std::length_error("Trace v5 too many arguments");
    write_u32(out, static_cast<std::uint32_t>(args.size()));
    for (const auto& a : args) {
        encode_host_value_into(out, a);
    }
    return out;
}

bool decode_host_arguments(std::span<const std::uint8_t> bytes, std::vector<HostValue>& out) {
    std::span<const std::uint8_t> cur = bytes;
    std::uint32_t count = 0;
    if (!read_u32(cur, count) || count > 65536U) {
        return false;
    }
    if (count > cur.size() / 5) return false;
    out.resize(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        if (!decode_host_value(cur, out[i])) {
            return false;
        }
    }
    return cur.empty();
}

ParallelTraceRecorder::Reservation::~Reservation() {
    if (active_ && owner_) {
        owner_->release_reservation(reserved_bytes_);
    }
}

ParallelTraceRecorder::Reservation::Reservation(Reservation&& other) noexcept
    : owner_(other.owner_),
      active_(other.active_),
      permitted_(other.permitted_),
      dropped_optional_(other.dropped_optional_),
      overflow_failed_(other.overflow_failed_),
      truncated_(other.truncated_),
      reserved_bytes_(other.reserved_bytes_) {
    other.owner_ = nullptr;
    other.active_ = false;
    other.reserved_bytes_ = 0;
}

ParallelTraceRecorder::Reservation&
ParallelTraceRecorder::Reservation::operator=(Reservation&& other) noexcept {
    if (this != &other) {
        if (active_ && owner_) {
            owner_->release_reservation(reserved_bytes_);
        }
        owner_ = other.owner_;
        active_ = other.active_;
        permitted_ = other.permitted_;
        dropped_optional_ = other.dropped_optional_;
        overflow_failed_ = other.overflow_failed_;
        truncated_ = other.truncated_;
        reserved_bytes_ = other.reserved_bytes_;
        other.owner_ = nullptr;
        other.active_ = false;
        other.reserved_bytes_ = 0;
    }
    return *this;
}

ParallelTraceRecorder::ParallelTraceRecorder(ParallelTraceManifest manifest,
                                             std::uint64_t max_bytes,
                                             SchedulerMetrics* metrics, Access access)
    : access_(access), manifest_(std::move(manifest)),
      max_bytes_(max_bytes),
      metrics_(metrics) {
    manifest_.format_version = 5;
    if (manifest_.chunk_interval == 0) {
        manifest_.chunk_interval = 2048;
    }
    if (manifest_.recording_policy == TraceRecordingPolicy::Redacted ||
        manifest_.recording_policy == TraceRecordingPolicy::MetadataOnly) {
        manifest_.redacted = true;
        manifest_.arguments.clear();
    }
}

std::size_t ParallelTraceRecorder::estimate_event_bytes(const ParallelTraceEvent& event) const noexcept {
    std::size_t payload_sz = event.payload.size();
    if (manifest_.recording_policy != TraceRecordingPolicy::Full &&
        (event.kind == ParallelEventKind::HostSubmit || event.kind == ParallelEventKind::HostComplete)) {
        payload_sz = 0;
    }
    return kFixedEventWireBytes + payload_sz;
}

void ParallelTraceRecorder::apply_policy(ParallelTraceEvent& event) {
    if (manifest_.recording_policy == TraceRecordingPolicy::Full) {
        return;
    }
    if (event.kind == ParallelEventKind::HostSubmit || event.kind == ParallelEventKind::HostComplete) {
        event.payload.clear();
    } else if (manifest_.recording_policy == TraceRecordingPolicy::MetadataOnly) {
        event.payload.clear();
    }
}

ParallelTraceRecorder::Reservation ParallelTraceRecorder::reserve(ParallelEventKind kind,
                                                                  std::size_t payload_bytes) {
    Reservation res;
    res.owner_ = this;

    if (manifest_.recording_policy != TraceRecordingPolicy::Full &&
        (kind == ParallelEventKind::HostSubmit || kind == ParallelEventKind::HostComplete)) {
        payload_bytes = 0;
    } else if (manifest_.recording_policy == TraceRecordingPolicy::MetadataOnly) {
        payload_bytes = 0;
    }
    const std::size_t need = kFixedEventWireBytes + payload_bytes;

    std::lock_guard<std::mutex> lock(mutex_);
    if (overflow_failed_.load(std::memory_order_relaxed)) {
        res.overflow_failed_ = true;
        return res;
    }
    if (truncated_.load(std::memory_order_relaxed)) {
        ++dropped_optional_;
        res.truncated_ = true;
        if (metrics_) metrics_->inc_trace_dropped();
        return res;
    }

    if (payload_bytes > 64ULL * 1024 * 1024 || (max_bytes_ > 0 && need > max_bytes_ - committed_bytes_ - reserved_bytes_)) {
        switch (manifest_.overflow_policy) {
        case TraceOverflowPolicy::DropOptional:
            if (is_optional_trace_event(kind)) {
                ++dropped_optional_;
                res.dropped_optional_ = true;
                if (metrics_) metrics_->inc_trace_dropped();
                return res;
            }
            manifest_.truncated = true;
            truncated_.store(true, std::memory_order_release);
            ++dropped_optional_;
            res.truncated_ = true;
            if (metrics_) metrics_->inc_trace_dropped();
            return res;
        case TraceOverflowPolicy::Truncate:
            manifest_.truncated = true;
            truncated_.store(true, std::memory_order_release);
            ++dropped_optional_;
            res.truncated_ = true;
            if (metrics_) metrics_->inc_trace_dropped();
            return res;
        case TraceOverflowPolicy::FailRun:
            manifest_.truncated = true;
            manifest_.complete = false;
            truncated_.store(true, std::memory_order_release);
            overflow_failed_.store(true, std::memory_order_release);
            res.overflow_failed_ = true;
            return res;
        }
    }

    reserved_bytes_ += need;
    res.active_ = true;
    res.permitted_ = true;
    res.reserved_bytes_ = need;
    return res;
}

void ParallelTraceRecorder::release_reservation(std::size_t bytes) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    if (bytes <= reserved_bytes_) {
        reserved_bytes_ -= bytes;
    } else {
        reserved_bytes_ = 0;
    }
}

std::uint64_t ParallelTraceRecorder::commit_reserved(Reservation reservation,
                                                     ParallelTraceEvent event) {
    if (!reservation.permitted_ || reservation.owner_ != this) {
        return 0;
    }
    apply_policy(event);
    const std::size_t actual_bytes = estimate_event_bytes(event);

    std::lock_guard<std::mutex> lock(mutex_);
    if (actual_bytes > reservation.reserved_bytes_) {
        manifest_.truncated = true;
        manifest_.complete = false;
        truncated_.store(true);
        overflow_failed_.store(true);
    }
    if (reservation.reserved_bytes_ <= reserved_bytes_) {
        reserved_bytes_ -= reservation.reserved_bytes_;
    } else {
        reserved_bytes_ = 0;
    }
    reservation.active_ = false;
    reservation.reserved_bytes_ = 0;

    if (overflow_failed_.load(std::memory_order_relaxed)) {
        return 0;
    }
    return append_locked(std::move(event), actual_bytes);
}

// Long streams can grow to millions of references. Reserve a larger
// block once there is sustained traffic, capped by the logical budget.
void ParallelTraceRecorder::reserve_run() {
    constexpr std::size_t batch = 1 << 20;
    repeats_.reserve(max_bytes_ ? std::min<std::size_t>(batch, max_bytes_ / kFixedEventWireBytes) : batch);
}

std::uint64_t ParallelTraceRecorder::append_locked(ParallelTraceEvent event, std::size_t bytes) {
    event.commit_seq = next_seq_;
    bool repeated = false;
    if (next_seq_ <= kPackingLimit && repeatable(event)) {
        if (recent_.empty()) recent_.resize(kDictionarySize);
        repeated = try_repeat(event.kind, event.task_canonical, event.related_task_canonical,
                              event.object_id, event.value_i64, event.value_u64, event.worker_id);
        if (!repeated) {
            auto& slot = recent_[index(event.kind, event.task_canonical, event.related_task_canonical,
                                       event.object_id, event.value_i64, event.worker_id)];
            slot = {next_seq_, event.value_u64, event.task_canonical, event.related_task_canonical,
                    event.object_id, event.value_i64, event.worker_id, event.kind};
        }
    }
    if (!repeated) events_.push_back(std::move(event));
    // Charge the uncompressed size, so compression cannot change a
    // program's overflow decision or admit an unbounded replay.
    committed_bytes_ += bytes;
    if (metrics_) metrics_->inc_trace_recorded(1, bytes);
    return next_seq_++;
}

std::uint64_t ParallelTraceRecorder::record(ParallelTraceEvent event) {
    if (event.payload.empty()) {
        // No redaction or variable space is required. Reserve and commit
        // under the same lock, retaining the slow path for overflow policy.
        std::lock_guard lock(mutex_);
        if (!truncated() && !overflow_failed() && (!max_bytes_ ||
            kFixedEventWireBytes <= max_bytes_ - committed_bytes_ - reserved_bytes_)) {
            return append_locked(std::move(event), kFixedEventWireBytes);
        }
    }
    Reservation res = reserve(event.kind, event.payload.size());
    if (!res.permitted()) {
        return 0;
    }
    return commit_reserved(std::move(res), std::move(event));
}

void ParallelTraceRecorder::record_dispatches(std::uint64_t task, std::uint32_t worker, std::uint32_t count) {
    if (!count) return;
    const ParallelTraceEvent dispatch{0, ParallelEventKind::TaskDispatch, task, 0, 0, 0, 0, worker, {}};
    {
        std::lock_guard lock(mutex_);
        // Consecutive dispatches of the same pure computation can all
        // refer back one event. The first follows normal dictionary rules.
        const auto bytes = std::uint64_t{count} * kFixedEventWireBytes;
        if (!truncated() && !overflow_failed() && next_seq_ + count - 1 <= kPackingLimit &&
            (!max_bytes_ || bytes <= max_bytes_ - committed_bytes_ - reserved_bytes_)) {
            append_locked(dispatch, kFixedEventWireBytes);
            repeats_.insert(repeats_.end(), count - 1, 1);
            next_seq_ += count - 1;
            committed_bytes_ += bytes - kFixedEventWireBytes;
            if (metrics_) metrics_->inc_trace_recorded(count - 1, bytes - kFixedEventWireBytes);
            return;
        }
    }
    // Preserve the exact event at which the configured limit applies.
    for (std::uint32_t i = 0; i < count; ++i) record(dispatch);
}

std::uint64_t ParallelTraceRecorder::bytes_recorded() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return committed_bytes_;
}

std::uint64_t ParallelTraceRecorder::event_count() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return next_seq_ - 1;
}

std::uint64_t ParallelTraceRecorder::dropped_optional_events() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return dropped_optional_;
}

void ParallelTraceRecorder::finish() {
    std::lock_guard<std::mutex> lock(mutex_);
    manifest_.complete = !manifest_.truncated && !overflow_failed();
}

ParallelTraceFile ParallelTraceRecorder::snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    ParallelTraceFile file{manifest_, {}, dropped_optional_};
    file.events.reserve(next_seq_ - 1);
    auto literal = events_.begin();
    std::size_t pair = 0;
    for (std::uint64_t seq = 1; seq < next_seq_; ++seq) {
        if (literal != events_.end() && literal->commit_seq == seq) {
            file.events.push_back(*literal++);
        } else {
            const auto code = repeats_.at(pair++);
            if (!expand_repeat(file.events, code & 65535, code >> 16))
                throw std::logic_error("invalid trace repetition");
        }
    }
    return file;
}

ParallelTraceFile ParallelTraceRecorder::host_snapshot() const {
    std::lock_guard lock(mutex_);
    ParallelTraceFile file{manifest_, {}, dropped_optional_};
    for (const auto& ev : events_) {
        if (ev.kind == ParallelEventKind::HostSubmit || ev.kind == ParallelEventKind::HostComplete)
            file.events.push_back(ev);
    }
    return file;
}

static std::vector<std::uint8_t> encode_stream(const ParallelTraceManifest& m,
        std::span<const ParallelTraceEvent> literals, std::span<const std::uint32_t> repeats,
        std::uint64_t dropped) {
    std::vector<std::uint8_t> out;
    out.reserve(512 + literals.size() * 64 + repeats.size());

    // 1. Magic header (16 bytes).
    out.insert(out.end(), kTraceV5Magic.begin(), kTraceV5Magic.end());

    // 2. Manifest frame.
    out.insert(out.end(), kTagManifest.begin(), kTagManifest.end());
    write_u32(out, m.format_version);
    out.insert(out.end(), m.image_digest.begin(), m.image_digest.end());
    write_u32(out, m.worker_count);
    write_u64(out, m.seed);
    write_u32(out, m.max_tasks);
    write_u64(out, m.max_steps);
    write_u64(out, m.max_heap_cells);
    write_u8(out, static_cast<std::uint8_t>(m.recording_policy));
    write_u8(out, static_cast<std::uint8_t>(m.overflow_policy));
    write_u8(out, m.redacted ? 1 : 0);
    write_u8(out, m.truncated ? 1 : 0);
    write_u8(out, m.complete ? 1 : 0);
    write_u32(out, std::max<std::uint32_t>(1, m.chunk_interval));
    if (m.arguments.size() > 65536) throw std::length_error("Trace v5 too many program arguments");
    write_u32(out, static_cast<std::uint32_t>(m.arguments.size()));
    for (const auto& arg : m.arguments) {
        write_str(out, arg);
    }

    // 3. Event stream with periodic SHA-256 chunk integrity records.
    const std::uint32_t chunk_interval = std::max<std::uint32_t>(1, m.chunk_interval);
    util::Sha256 chunk_hash;
    std::uint32_t in_chunk = 0;

    const auto emit_chunk_hash = [&]() {
        const auto digest = chunk_hash.finish();
        out.insert(out.end(), kTagChunkHash.begin(), kTagChunkHash.end());
        write_u32(out, in_chunk);
        out.insert(out.end(), digest.begin(), digest.end());
        chunk_hash = util::Sha256{};
        in_chunk = 0;
    };

    const auto count = literals.size() + repeats.size();
    std::size_t literal = 0, pair = 0;
    for (std::size_t seq = 1; seq <= count;) {
        const std::size_t before = out.size();
        if (repeats.empty() || (literal < literals.size() && literals[literal].commit_seq == seq)) {
            encode_event_raw(out, literals[literal++]);
            ++seq;
            ++in_chunk;
        } else {
            const auto end = literal < literals.size() ? literals[literal].commit_seq : count + 1;
            const auto n = static_cast<std::uint32_t>(std::min<std::uint64_t>(end - seq, chunk_interval - in_chunk));
            out.insert(out.end(), kTagRepeat.begin(), kTagRepeat.end());
            write_u32(out, n);
            // One byte for nearby identical events (high bit set
            // for a unit sequence increment). Zero escapes to the
            // full distance and increment for interleaved producers.
            const auto codes = repeats.subspan(pair, n);
            for (std::size_t i = 0; i < n;) {
                // 0x80 has distance zero, previously invalid. Copy a
                // periodic run of reference codes within this group.
                // Distances and deltas apply at each new event position.
                std::size_t period = 1;
                while (period <= 8 && period <= i && codes[i] != codes[i - period]) ++period;
                if (period <= 8 && period <= i && n - i >= 6) {
                    const auto end = std::min<std::size_t>(n, i + UINT16_MAX);
                    auto j = i;
                    while (end - j >= 16 &&
                           !std::memcmp(codes.data() + j, codes.data() + j - period, 16 * sizeof(codes[0]))) j += 16;
                    while (j < end && codes[j] == codes[j - period]) ++j;
                    if (j - i >= 6) {
                        write_u8(out, 128);
                        write_u8(out, static_cast<std::uint8_t>(period));
                        write_u8(out, static_cast<std::uint8_t>(j - i));
                        write_u8(out, static_cast<std::uint8_t>((j - i) >> 8));
                        i = j;
                        continue;
                    }
                }
                const auto code = codes[i++];
                const auto distance = code & 65535;
                const auto delta = code >> 16;
                if (distance < 128 && delta < 2) {
                    write_u8(out, static_cast<std::uint8_t>(distance | (delta << 7)));
                } else {
                    write_u8(out, 0);
                    write_u32(out, code);
                }
            }
            pair += n;
            seq += n;
            in_chunk += n;
        }
        chunk_hash.update(std::span<const std::uint8_t>(out.data() + before, out.size() - before));
        if (in_chunk == chunk_interval) emit_chunk_hash();
    }
    if (in_chunk > 0) {
        emit_chunk_hash();
    }

    // 4. Footer frame with whole-stream SHA-256 checksum.
    out.insert(out.end(), kTagFooter.begin(), kTagFooter.end());
    write_u8(out, m.complete ? 1 : 0);
    write_u64(out, count);
    write_u64(out, dropped);
    write_u8(out, m.truncated ? 1 : 0);
    write_u8(out, m.redacted ? 1 : 0);

    util::Sha256 total_hash;
    total_hash.update(out);
    const auto final_digest = total_hash.finish();
    out.insert(out.end(), final_digest.begin(), final_digest.end());
    return out;
}

std::vector<std::uint8_t> ParallelTraceRecorder::encode_file(const ParallelTraceFile& file) {
    return encode_stream(file.manifest, file.events, {}, file.dropped_optional_events);
}

std::vector<std::uint8_t> ParallelTraceRecorder::encode() const {
    std::lock_guard lock(mutex_);
    return encode_stream(manifest_, events_, repeats_, dropped_optional_);
}

bool ParallelTraceRecorder::write_to_file(const std::filesystem::path& path,
                                          std::string* error_out) const {
    const auto encoded = encode();
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out.is_open()) {
        if (error_out) {
            *error_out = "failed to open trace output file '" + path.string() + "'";
        }
        return false;
    }
    out.write(reinterpret_cast<const char*>(encoded.data()),
              static_cast<std::streamsize>(encoded.size()));
    if (!out.good()) {
        if (error_out) {
            *error_out = "failed writing trace file '" + path.string() + "'";
        }
        return false;
    }
    return true;
}

TraceDecodeResult ParallelTraceRecorder::decode(std::span<const std::uint8_t> bytes) {
    TraceDecodeResult result;
    if (!is_trace_v5(bytes)) {
        result.error = "not a Trace v5 file (missing NEURA_TRACE_V5 header)";
        return result;
    }
    if (bytes.size() < kTraceV5Magic.size() + 32) {
        result.error = "Trace v5 file truncated before footer checksum";
        return result;
    }

    // Verify whole-stream SHA-256 footer digest first.
    const std::size_t digest_offset = bytes.size() - 32;
    util::Sha256 total_hash;
    total_hash.update(bytes.subspan(0, digest_offset));
    const auto expected_digest = total_hash.finish();
    if (std::memcmp(expected_digest.data(), bytes.data() + digest_offset, 32) != 0) {
        result.error = "Trace v5 stream SHA-256 checksum mismatch (corrupted or truncated file)";
        return result;
    }

    std::span<const std::uint8_t> cur = bytes.subspan(kTraceV5Magic.size(), digest_offset - kTraceV5Magic.size());
    if (cur.size() < 4 || std::memcmp(cur.data(), kTagManifest.data(), 4) != 0) {
        result.error = "Trace v5 missing MNFT manifest section";
        return result;
    }
    cur = cur.subspan(4);

    ParallelTraceManifest& m = result.trace.manifest;
    std::uint8_t rec_byte = 0;
    std::uint8_t ov_byte = 0;
    std::uint8_t red_byte = 0;
    std::uint8_t trunc_byte = 0;
    std::uint8_t comp_byte = 0;
    std::uint32_t arg_count = 0;

    if (!read_u32(cur, m.format_version) || m.format_version != 5) {
        result.error = "unsupported Trace v5 manifest version";
        return result;
    }
    if (cur.size() < 32) {
        result.error = "Trace v5 truncated manifest digest";
        return result;
    }
    std::memcpy(m.image_digest.data(), cur.data(), 32);
    cur = cur.subspan(32);

    if (!read_u32(cur, m.worker_count) ||
        !read_u64(cur, m.seed) ||
        !read_u32(cur, m.max_tasks) ||
        !read_u64(cur, m.max_steps) ||
        !read_u64(cur, m.max_heap_cells) ||
        !read_u8(cur, rec_byte) ||
        !read_u8(cur, ov_byte) ||
        !read_u8(cur, red_byte) ||
        !read_u8(cur, trunc_byte) ||
        !read_u8(cur, comp_byte) ||
        !read_u32(cur, m.chunk_interval) ||
        !read_u32(cur, arg_count) ||
        arg_count > 65536U || arg_count > cur.size() / 4 ||
        rec_byte > static_cast<unsigned>(TraceRecordingPolicy::MetadataOnly) ||
        ov_byte > static_cast<unsigned>(TraceOverflowPolicy::Truncate) ||
        trunc_byte > 1 || red_byte > 1 || comp_byte > 1 || !m.worker_count || m.worker_count > 1024) {
        result.error = "Trace v5 malformed manifest fields";
        return result;
    }
    m.recording_policy = static_cast<TraceRecordingPolicy>(rec_byte);
    m.overflow_policy = static_cast<TraceOverflowPolicy>(ov_byte);
    m.redacted = (red_byte != 0);
    m.truncated = (trunc_byte != 0);
    m.complete = (comp_byte != 0);
    m.arguments.resize(arg_count);
    for (std::uint32_t i = 0; i < arg_count; ++i) {
        if (!read_str(cur, m.arguments[i])) {
            result.error = "Trace v5 malformed manifest argument";
            return result;
        }
    }

    util::Sha256 chunk_hash;
    std::uint32_t in_chunk = 0;
    bool seen_footer = false;

    while (!cur.empty()) {
        if (cur.size() < 4) {
            result.error = "Trace v5 truncated record tag";
            return result;
        }
        const std::uint8_t* record_start = cur.data();
        std::array<char, 4> tag{};
        std::memcpy(tag.data(), cur.data(), 4);
        cur = cur.subspan(4);

        if (tag == kTagEvent) {
            ParallelTraceEvent ev;
            if (!decode_event_body(cur, ev) || ev.commit_seq != result.trace.events.size() + 1 ||
                to_string(ev.kind) == "Unknown" || (ev.worker_id != UINT32_MAX && ev.worker_id >= m.worker_count)) {
                result.error = "Trace v5 malformed EVNT event record";
                return result;
            }
            const std::size_t raw_len = static_cast<std::size_t>(cur.data() - record_start);
            chunk_hash.update(std::span<const std::uint8_t>(record_start, raw_len));
            ++in_chunk;
            result.trace.events.push_back(std::move(ev));
        } else if (tag == kTagRepeat) {
            std::uint32_t count = 0;
            if (!read_u32(cur, count) || count == 0 ||
                count > kPackingLimit || result.trace.events.size() > kPackingLimit - count ||
                in_chunk > m.chunk_interval || count > m.chunk_interval - in_chunk) {
                result.error = "Trace v5 malformed RPT5 count";
                return result;
            }
            std::array<std::uint32_t, 8> history{};
            for (std::uint32_t i = 0; i < count;) {
                std::uint8_t byte = 0, period = 0;
                std::uint32_t code = 0, run = 1;
                if (!read_u8(cur, byte) || (!byte && !read_u32(cur, code))) {
                    result.error = "Trace v5 truncated RPT5 reference";
                    return result;
                }
                if (byte == 128) {
                    std::uint8_t lo = 0, hi = 0;
                    if (!read_u8(cur, period) || !read_u8(cur, lo) || !read_u8(cur, hi)) {
                        result.error = "Trace v5 truncated RPT5 run";
                        return result;
                    }
                    run = lo + (static_cast<std::uint32_t>(hi) << 8);
                    if (!period || period > history.size() || period > i || !run || run > count - i) {
                        result.error = "Trace v5 invalid RPT5 run";
                        return result;
                    }
                } else if (byte) code = (byte & 127) | ((byte >> 7) << 16);
                for (std::uint32_t j = 0; j < run; ++j, ++i) {
                    if (period) code = history[(i - period) % history.size()];
                    history[i % history.size()] = code;
                    if (!expand_repeat(result.trace.events, code & 65535, code >> 16)) {
                        result.error = "Trace v5 invalid RPT5 reference";
                        return result;
                    }
                }
            }
            chunk_hash.update({record_start, static_cast<std::size_t>(cur.data() - record_start)});
            in_chunk += count;
        } else if (tag == kTagChunkHash) {
            std::uint32_t count = 0;
            if (!read_u32(cur, count) || cur.size() < 32) {
                result.error = "Trace v5 malformed CHNK record";
                return result;
            }
            if (count != in_chunk) {
                result.error = "Trace v5 CHNK event count mismatch";
                return result;
            }
            const auto expected_chunk = chunk_hash.finish();
            if (std::memcmp(expected_chunk.data(), cur.data(), 32) != 0) {
                result.error = "Trace v5 CHNK SHA-256 chunk checksum mismatch";
                return result;
            }
            cur = cur.subspan(32);
            chunk_hash = util::Sha256{};
            in_chunk = 0;
        } else if (tag == kTagFooter) {
            std::uint8_t footer_complete = 0;
            std::uint64_t footer_events = 0;
            std::uint64_t footer_dropped = 0;
            std::uint8_t footer_trunc = 0;
            std::uint8_t footer_red = 0;
            if (!read_u8(cur, footer_complete) ||
                !read_u64(cur, footer_events) ||
                !read_u64(cur, footer_dropped) ||
                !read_u8(cur, footer_trunc) ||
                !read_u8(cur, footer_red) || footer_red != red_byte ||
                footer_trunc != trunc_byte || footer_complete != comp_byte ||
                !cur.empty()) {
                result.error = "Trace v5 malformed FOOT footer";
                return result;
            }
            if (in_chunk != 0) {
                result.error = "Trace v5 events unverified by CHNK checksum before footer";
                return result;
            }
            if (footer_events != result.trace.events.size()) {
                result.error = "Trace v5 footer event count mismatch";
                return result;
            }
            m.complete = (footer_complete != 0);
            m.truncated = (footer_trunc != 0);
            m.redacted = (footer_red != 0);
            result.trace.dropped_optional_events = footer_dropped;
            seen_footer = true;
            break;
        } else {
            result.error = "Trace v5 unknown section tag";
            return result;
        }
    }

    if (!seen_footer) {
        result.error = "Trace v5 missing FOOT footer";
        return result;
    }

    result.ok = true;
    return result;
}

TraceDecodeResult ParallelTraceRecorder::read_from_file(const std::filesystem::path& path) {
    TraceDecodeResult result;
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in.is_open()) {
        result.error = "failed to open Trace v5 file '" + path.string() + "'";
        return result;
    }
    const auto sz = in.tellg();
    if (sz < 0) {
        result.error = "failed reading size of Trace v5 file '" + path.string() + "'";
        return result;
    }
    in.seekg(0, std::ios::beg);
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(sz));
    if (!bytes.empty()) {
        in.read(reinterpret_cast<char*>(bytes.data()), sz);
    }
    if (!in) {
        result.error = "failed reading bytes from Trace v5 file '" + path.string() + "'";
        return result;
    }
    return decode(bytes);
}

ParallelTraceReplayer::ParallelTraceReplayer(ParallelTraceFile trace,
                                             const nvr::Image& image,
                                             std::span<const std::string> arguments)
    : trace_(std::move(trace)) {
    const auto& m = trace_.manifest;
    if (m.format_version != 5) {
        validation_error_ = ReplayDiagnostic{
            ReplayDiagnostic::Kind::CorruptOrIncompatible, 0,
            ParallelEventKind::TaskDispatch, 0, ParallelEventKind::TaskDispatch, 0,
            "Trace version mismatch: expected version 5"};
        return;
    }
    if (!m.complete) {
        validation_error_ = ReplayDiagnostic{
            ReplayDiagnostic::Kind::CorruptOrIncompatible, 0,
            ParallelEventKind::TaskDispatch, 0, ParallelEventKind::TaskDispatch, 0,
            "Trace v5 is incomplete (recording did not finish cleanly)"};
        return;
    }
    if (m.redacted || m.recording_policy != TraceRecordingPolicy::Full) {
        validation_error_ = ReplayDiagnostic{
            ReplayDiagnostic::Kind::CorruptOrIncompatible, 0,
            ParallelEventKind::TaskDispatch, 0, ParallelEventKind::TaskDispatch, 0,
            "Trace v5 was recorded with a redacted/metadata-only policy and cannot be replayed deterministically"};
        return;
    }
    if (m.truncated) {
        validation_error_ = ReplayDiagnostic{
            ReplayDiagnostic::Kind::CorruptOrIncompatible, 0,
            ParallelEventKind::TaskDispatch, 0, ParallelEventKind::TaskDispatch, 0,
            "Trace v5 was truncated on overflow and cannot be replayed deterministically"};
        return;
    }
    if (compute_image_digest(image) != m.image_digest) {
        validation_error_ = ReplayDiagnostic{
            ReplayDiagnostic::Kind::CorruptOrIncompatible, 0,
            ParallelEventKind::TaskDispatch, 0, ParallelEventKind::TaskDispatch, 0,
            "Trace v5 image digest mismatch: program does not match recorded image"};
        return;
    }
    if (m.arguments.size() != arguments.size() ||
        !std::equal(m.arguments.begin(), m.arguments.end(), arguments.begin())) {
        validation_error_ = ReplayDiagnostic{
            ReplayDiagnostic::Kind::CorruptOrIncompatible, 0,
            ParallelEventKind::TaskDispatch, 0, ParallelEventKind::TaskDispatch, 0,
            "Trace v5 command-line arguments differ from recorded run"};
        return;
    }

    valid_ = true;
    advance_past_optional_locked();
}

void ParallelTraceReplayer::advance_past_optional_locked() noexcept {
    while (cursor_ < trace_.events.size() &&
           is_optional_trace_event(trace_.events[cursor_].kind)) {
        ++cursor_;
    }
}

void ParallelTraceReplayer::advance_past_non_semantic_locked() noexcept {
    while (cursor_ < trace_.events.size() &&
           !is_semantic_replay_event(trace_.events[cursor_].kind)) {
        ++cursor_;
    }
}

std::size_t ParallelTraceReplayer::cursor() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return cursor_;
}

bool ParallelTraceReplayer::at_end() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return cursor_ >= trace_.events.size();
}

std::uint64_t ParallelTraceReplayer::current_cursor_seq() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    if (cursor_ >= trace_.events.size()) {
        return 0;
    }
    return trace_.events[cursor_].commit_seq;
}

ParallelTraceReplayer::GateResult ParallelTraceReplayer::try_consume(
    ParallelEventKind expected_kind,
    std::uint64_t task_canonical,
    std::optional<std::uint64_t> expected_object_id,
    std::optional<std::uint64_t> expected_related_task) {
    return try_consume_impl(expected_kind, task_canonical, expected_object_id,
                            expected_related_task, false);
}

ParallelTraceReplayer::GateResult ParallelTraceReplayer::try_consume_committed(
    ParallelEventKind expected_kind,
    std::uint64_t task_canonical,
    std::optional<std::uint64_t> expected_object_id,
    std::optional<std::uint64_t> expected_related_task) {
    return try_consume_impl(expected_kind, task_canonical, expected_object_id,
                            expected_related_task, true);
}

ParallelTraceReplayer::GateResult ParallelTraceReplayer::try_consume_impl(
    ParallelEventKind expected_kind,
    std::uint64_t task_canonical,
    std::optional<std::uint64_t> expected_object_id,
    std::optional<std::uint64_t> expected_related_task,
    bool semantic_only) {
    GateResult res;
    std::lock_guard<std::mutex> lock(mutex_);
    if (!valid_) {
        res.outcome = GateOutcome::Diverged;
        res.diagnostic = validation_error_;
        return res;
    }
    if (sticky_error_) {
        res.outcome = GateOutcome::Diverged;
        res.diagnostic = *sticky_error_;
        return res;
    }

    const auto advance = [&]() noexcept {
        if (semantic_only) {
            advance_past_non_semantic_locked();
        } else {
            advance_past_optional_locked();
        }
    };
    const auto skip_event = [semantic_only](ParallelEventKind k) noexcept {
        return semantic_only ? !is_semantic_replay_event(k) : is_optional_trace_event(k);
    };

    advance();
    if (cursor_ >= trace_.events.size()) {
        ReplayDiagnostic diag{
            ReplayDiagnostic::Kind::EndOfTrace,
            0, expected_kind, task_canonical, expected_kind, task_canonical,
            "Replay ran past end of recorded Trace v5 while executing " +
                std::string(to_string(expected_kind)) + " on task " + std::to_string(task_canonical)};
        sticky_error_ = diag;
        res.outcome = GateOutcome::Diverged;
        res.diagnostic = std::move(diag);
        return res;
    }

    const ParallelTraceEvent& cur = trace_.events[cursor_];
    if (cur.task_canonical == task_canonical) {
        const bool kind_match = (cur.kind == expected_kind);
        const bool obj_match = !expected_object_id || cur.object_id == *expected_object_id;
        const bool rel_match = !expected_related_task ||
                               cur.related_task_canonical == *expected_related_task;
        if (kind_match && obj_match && rel_match) {
            res.outcome = GateOutcome::Matched;
            res.event = cur;
            ++cursor_;
            advance();
            return res;
        }

        std::ostringstream msg;
        msg << "Replay program divergence at commit_seq=" << cur.commit_seq
            << " for task " << task_canonical << ": expected " << to_string(cur.kind);
        if (expected_object_id && cur.object_id != *expected_object_id) {
            msg << " (object " << cur.object_id << " vs " << *expected_object_id << ")";
        }
        msg << ", got " << to_string(expected_kind);

        ReplayDiagnostic diag{
            ReplayDiagnostic::Kind::ProgramDivergence,
            cur.commit_seq, cur.kind, cur.task_canonical,
            expected_kind, task_canonical, msg.str()};
        sticky_error_ = diag;
        res.outcome = GateOutcome::Diverged;
        res.diagnostic = std::move(diag);
        return res;
    }

    // Current event belongs to another task. Check ahead on `task_canonical`'s own
    // timeline to verify this task is genuinely scheduled later vs diverged already.
    for (std::size_t i = cursor_ + 1; i < trace_.events.size(); ++i) {
        const ParallelTraceEvent& ahead = trace_.events[i];
        if (skip_event(ahead.kind)) {
            continue;
        }
        if (ahead.task_canonical == task_canonical) {
            const bool kind_match = (ahead.kind == expected_kind);
            const bool obj_match = !expected_object_id || ahead.object_id == *expected_object_id;
            if (kind_match && obj_match) {
                res.outcome = GateOutcome::WaitTurn;
                return res;
            }
            std::ostringstream msg;
            msg << "Replay program divergence on task " << task_canonical
                << " ahead of cursor=" << cur.commit_seq << ": next recorded event for task is "
                << to_string(ahead.kind) << " at commit_seq=" << ahead.commit_seq
                << ", but program attempted " << to_string(expected_kind);
            ReplayDiagnostic diag{
                ReplayDiagnostic::Kind::ProgramDivergence,
                ahead.commit_seq, ahead.kind, ahead.task_canonical,
                expected_kind, task_canonical, msg.str()};
            sticky_error_ = diag;
            res.outcome = GateOutcome::Diverged;
            res.diagnostic = std::move(diag);
            return res;
        }
    }

    ReplayDiagnostic diag{
        ReplayDiagnostic::Kind::ProgramDivergence,
        cur.commit_seq, cur.kind, cur.task_canonical,
        expected_kind, task_canonical,
        "Replay program divergence: task " + std::to_string(task_canonical) +
            " attempted unexpected " + std::string(to_string(expected_kind)) +
            " with no matching future event in trace (cursor at commit_seq=" +
            std::to_string(cur.commit_seq) + ", owner task=" + std::to_string(cur.task_canonical) + ")"};
    sticky_error_ = diag;
    res.outcome = GateOutcome::Diverged;
    res.diagnostic = std::move(diag);
    return res;
}

std::optional<ParallelTraceEvent> ParallelTraceReplayer::try_peek_current() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (cursor_ >= trace_.events.size()) {
        return std::nullopt;
    }
    return trace_.events[cursor_];
}

ReplayDiagnostic ParallelTraceReplayer::diagnose_stall() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (sticky_error_) {
        return *sticky_error_;
    }
    if (cursor_ >= trace_.events.size()) {
        return ReplayDiagnostic{
            ReplayDiagnostic::Kind::EndOfTrace, 0,
            ParallelEventKind::RunResultHeader, 0, ParallelEventKind::RunResultHeader, 0,
            "Replay reached end of trace before program completion"};
    }
    const ParallelTraceEvent& cur = trace_.events[cursor_];
    std::ostringstream msg;
    msg << "Replay dependency stall at commit_seq=" << cur.commit_seq
        << ": waiting for task " << cur.task_canonical
        << " to execute " << to_string(cur.kind)
        << " (object=" << cur.object_id << "), which never became runnable";
    return ReplayDiagnostic{
        ReplayDiagnostic::Kind::DependencyStall,
        cur.commit_seq, cur.kind, cur.task_canonical,
        cur.kind, cur.task_canonical, msg.str()};
}

} // namespace neura::nvm
