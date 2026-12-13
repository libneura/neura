#include "parallel_trace.hpp"

#include <algorithm>
#include <limits>

namespace neura::nvm::parallel_trace {
namespace {

constexpr std::array<std::uint8_t, 8> magic{'N', 'V', 'M', 'T', '5', 'I', '0', '1'};
constexpr std::array<std::uint8_t, 8> footer{'C', 'O', 'M', 'P', 'L', 'E', 'T', 'E'};
constexpr std::size_t overhead = magic.size() + Manifest{}.size() + footer.size() + 3 * 8;
constexpr std::size_t event_size = 7 * 8 + 2;

void put(std::vector<std::uint8_t>& out, std::uint64_t value) {
    for (unsigned shift = 0; shift < 64; shift += 8) out.push_back(static_cast<std::uint8_t>(value >> shift));
}

std::uint64_t get(std::span<const std::uint8_t>& bytes) {
    std::uint64_t value = 0;
    for (unsigned i = 0; i < 8; ++i) value |= std::uint64_t{bytes[i]} << (i * 8);
    bytes = bytes.subspan(8);
    return value;
}

// Detect incidental corruption, not tampering or unauthorized substitution.
std::uint64_t checksum(std::span<const std::uint8_t> bytes) {
    std::uint64_t hash = 14695981039346656037ULL;
    for (const auto byte : bytes) hash = (hash ^ byte) * 1099511628211ULL;
    return hash;
}

bool valid_kind(std::uint8_t kind) {
    return kind >= static_cast<std::uint8_t>(Kind::spawn) && kind <= static_cast<std::uint8_t>(Kind::limit);
}

} // namespace

Journal::Journal(Manifest manifest, std::size_t capacity) : manifest_(manifest), events_(capacity) {}

Journal::Ticket::~Ticket() {
    if (!owner_) return;
    const std::lock_guard lock(owner_->mutex_);
    --owner_->reserved_;
}

std::optional<Journal::Ticket> Journal::reserve() {
    const std::lock_guard lock(mutex_);
    if (state_ != State::open || reserved_ >= events_.size() - committed_) return std::nullopt;
    ++reserved_;
    return Ticket(*this);
}

bool Journal::finish(std::uint64_t outcome) {
    const std::lock_guard lock(mutex_);
    if (state_ != State::open || reserved_ != 0) return false;
    outcome_ = outcome;
    state_ = State::complete;
    return true;
}

void Journal::mark_incomplete() {
    const std::lock_guard lock(mutex_);
    if (state_ == State::open) state_ = State::incomplete;
}

State Journal::state() const {
    const std::lock_guard lock(mutex_);
    return state_;
}

std::vector<std::uint8_t> Journal::encode() const {
    // Finish and all writes synchronize here. Completed journals are immutable,
    // so allocation, serialization and checksum work need no lock.
    if (state() != State::complete) throw InvalidCapture("capture is not complete");
    if (committed_ > (std::numeric_limits<std::size_t>::max() - overhead) / event_size) {
        throw InvalidCapture("encoded size exceeds addressable range");
    }
    std::vector<std::uint8_t> out;
    out.reserve(overhead + committed_ * event_size);
    out.insert(out.end(), magic.begin(), magic.end());
    out.insert(out.end(), manifest_.begin(), manifest_.end());
    put(out, committed_);
    for (std::size_t i = 0; i < committed_; ++i) {
        const auto& [sequence, op] = events_[i];
        const auto kind = static_cast<std::uint8_t>(op.kind);
        if (!valid_kind(kind)) throw InvalidCapture("invalid event kind");
        for (const auto value : {sequence, op.task, op.site, op.occurrence, op.object, op.input, op.result}) {
            put(out, value);
        }
        out.push_back(kind);
        out.push_back(op.phase);
    }
    out.insert(out.end(), footer.begin(), footer.end());
    put(out, outcome_);
    put(out, checksum(out));
    return out;
}

Capture decode(std::span<const std::uint8_t> bytes, const Manifest& expected, std::size_t max_events) {
    if (bytes.size() < overhead || !std::ranges::equal(bytes.first(magic.size()), magic)) {
        throw InvalidCapture("invalid envelope header");
    }
    if (!std::ranges::equal(bytes.subspan(magic.size(), expected.size()), expected)) {
        throw InvalidCapture("incompatible manifest");
    }
    auto tail = bytes.last(8);
    auto body = bytes.subspan(magic.size() + expected.size());
    const auto count = get(body);
    const auto payload = bytes.size() - overhead;
    if (count > max_events || payload % event_size != 0 || count != payload / event_size) {
        throw InvalidCapture("invalid event count or length");
    }
    if (!std::ranges::equal(body.subspan(payload, footer.size()), footer)) {
        throw InvalidCapture("missing completion marker");
    }
    if (get(tail) != checksum(bytes.first(bytes.size() - 8))) throw InvalidCapture("capture checksum mismatch");
    Capture capture{expected, {}, 0};
    capture.events.reserve(static_cast<std::size_t>(count));
    for (std::uint64_t i = 0; i < count; ++i) {
        const auto sequence = get(body);
        if (sequence != i) throw InvalidCapture("noncontiguous sequence");
        Operation op{get(body), get(body), get(body), get(body), get(body), get(body),
                     static_cast<Kind>(body[0]), body[1]};
        if (!valid_kind(body[0])) throw InvalidCapture("invalid event kind");
        body = body.subspan(2);
        capture.events.push_back({sequence, op});
    }
    body = body.subspan(footer.size());
    capture.outcome = get(body);
    return capture;
}

} // namespace neura::nvm::parallel_trace
