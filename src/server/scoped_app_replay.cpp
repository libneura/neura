#include "server/scoped_app_replay.hpp"

#include "server/scoped_app_registry.hpp"
#include "util/sha256.hpp"

namespace neura::server::scoped_app_replay {
namespace {

namespace trace = nvm::parallel_trace;
using Registry = ScopedAppRegistry;
using Kind = Registry::Receipt::Kind;
using Stage = trace::ReceiptStage;
using Code = trace::ReceiptResult;
using namespace std::chrono_literals;

constexpr unsigned image_limit = 8U << 20;
constexpr unsigned event_limit = 1024;
constexpr unsigned step_limit = 200'000;
constexpr std::array<std::string_view, 3> targets{"/?alpha", "/?beta", "/?later"};
constexpr std::array deadlines{100ms, 2000ms, 2000ms};

[[noreturn]] void invalid(std::string_view message) {
    throw trace::InvalidCapture(std::string(message));
}

void require(bool condition, std::string_view message) {
    if (!condition) invalid(message);
}

void number(util::Sha256& hash, std::uint64_t value) {
    std::array<std::uint8_t, 8> bytes{};
    for (auto& byte : bytes) {
        byte = static_cast<std::uint8_t>(value);
        value >>= 8;
    }
    hash.update(bytes);
}

std::uint64_t word_at(const trace::Manifest& digest, unsigned index) {
    std::uint64_t value = 0;
    for (unsigned byte = 0; byte < 8; ++byte) value |= std::uint64_t{digest[8 * index + byte]} << (8 * byte);
    return value;
}

trace::Manifest manifest(std::span<const std::uint8_t> image, std::size_t capacity) {
    require(image.size() <= image_limit && capacity >= 1 && capacity <= event_limit, "scoped App archive quota");
    util::Sha256 hash;
    hash.update("NVM v5 synthetic shared-heap scoped App; 2 slots; tier0; 200000 steps; no live bindings\n");
    for (unsigned i = 0; i < targets.size(); ++i) {
        number(hash, targets[i].size());
        hash.update(targets[i]);
        number(hash, deadlines[i].count());
    }
    hash.update(image);
    return hash.finish();
}

trace::ScopedCall call_kind(Kind kind) {
    switch (kind) {
    case Kind::Assign: return trace::ScopedCall::assign;
    case Kind::Permit: return trace::ScopedCall::permit;
    case Kind::Respond: return trace::ScopedCall::respond;
    case Kind::Lookup: break;
    }
    invalid("unsupported scoped call");
}

class Audit {
public:
    explicit Audit(trace::Journal& journal, std::size_t capacity) {
        tickets_.reserve(capacity);
        for (std::size_t i = 0; i < capacity; ++i) {
            auto ticket = journal.reserve();
            require(ticket.has_value(), "could not reserve scoped trace before execution");
            tickets_.push_back(std::move(*ticket));
        }
    }

    explicit Audit(trace::Gate& gate) : gate_(&gate) {}

    void observe(trace::Operation op) {
        if (gate_) {
            const auto decision = gate_->commit(op);
            if (decision.status != trace::GateStatus::committed)
                invalid("scoped App replay divergence at record " + std::to_string(decision.sequence));
        } else {
            require(used_ < tickets_.size() && tickets_[used_].commit([&]() noexcept { return op; }),
                    "scoped App capture exhausted; incomplete");
        }
        ++used_;
    }

    void release_unused() { tickets_.clear(); }

private:
    trace::Gate* gate_ = nullptr;
    std::vector<trace::Journal::Ticket> tickets_;
    std::size_t used_ = 0;
};

class Signature final : public nvm::HostService {
public:
    explicit Signature(nvm::HostSignature signature) : signature_(std::move(signature)) {}
    const nvm::HostSignature& signature() const override { return signature_; }
    nvm::HostCompletion invoke(const nvm::HostRequest&) override {
        invalid("scoped App has no callable live provider");
    }
private:
    const nvm::HostSignature signature_;
};

const nvm::HostType u64{nvr::TypeKind::Unsigned, 64};
const nvm::HostType u32{nvr::TypeKind::Unsigned, 32};
const nvm::HostType text{nvr::TypeKind::Text};

class Driver final : private nvm::TaskObserver {
public:
    explicit Driver(const nvr::Image& image, Audit& audit)
        : audit_(audit), modes_(image.imports.size(), 2), vm_(image, std::span<const std::string>{}, limits()),
          routes_(vm_, 2, {[](const void* clock) noexcept {
              return *static_cast<const Registry::Clock::time_point*>(clock);
          }, &clock_}) {
        require(image.transferable_layouts.has_value() && image.imports.size() == 3 &&
                !image.native_library && image.callbacks.empty(), "unsupported synthetic shared-heap image");
        nvm::HostRegistry validators;
        std::array<Signature, 3> signatures{
            Signature({"neura.service.scoped.receive", 1, {}, {nvr::TypeKind::Object, {u64, text}}, u32}),
            Signature({"neura.service.scoped.permit", 1, {u64}, {}, u32}),
            Signature({"neura.service.scoped.respond", 1, {u64, u32, text}, {}, u32})};
        for (auto& signature : signatures) validators.add(signature);
        const auto bound = nvm::bind(image, validators);
        constexpr std::array kinds{Kind::Assign, Kind::Permit, Kind::Respond};
        for (unsigned i = 0; i < operations_.size(); ++i) {
            const auto which = std::ranges::find_if(signatures, [&](const auto& s) { return &s == bound.services[i]; });
            require(which != signatures.end(), "unexpected scoped service signature");
            operations_[i] = kinds[which - signatures.begin()];
        }
    }

    Report run() {
        enqueue(0);
        enqueue(1);
        until([&] { return pending(0, Kind::Assign) && pending(1, Kind::Assign); });
        require(slots_[0].pending->owner.task != slots_[1].pending->owner.task &&
                slots_[0].pending->owner.scope != slots_[1].pending->owner.scope, "logical scopes crossed");
        settle(1);
        settle(0);
        until([&] { return pending(0, Kind::Permit) && pending(1, Kind::Permit); });
        const auto expired = *slots_[0].pending;
        const auto beta_permit = *slots_[1].pending;
        require(!routes_.cancel(*slots_[0].key, Registry::Result::Timeout), "premature synthetic deadline");
        // Authoritative timeout at a synthetic monotonic instant. No wait or
        // real epoch enters the trace or a live provider.
        audit_.observe({0, 23, 1, expired.owner.scope, static_cast<std::uint64_t>(deadlines[0].count()),
                        vm_.tick(), trace::Kind::shared, 0});
        clock_ += deadlines[0];
        routes_.expire();
        require(!routes_.settle(expired) &&
                !vm_.scoped_host_request_scope(expired.owner.task, expired.sequence), "timed-out receipt remained live");
        receipt(0, expired, Stage::deadline, Code::timeout);
        settle(1);
        finish(1, "beta:11");
        require(!completed_, "the persistent VM retired with its first reply");
        enqueue(2);
        require(slots_[2].key->slot == slots_[1].key->slot &&
                slots_[2].key->generation != slots_[1].key->generation &&
                !routes_.settle(beta_permit), "physical slot reuse revived a receipt");
        finish(0, std::nullopt);
        until([&] { return pending(2, Kind::Assign); });
        settle(2);
        until([&] { return pending(2, Kind::Permit); });
        settle(2);
        finish(2, "later:12");
        until([&] { return completed_; });
        require(cancellations_ == 1 && responses_ == 2 && vm_.peak_pending_requests() == 2,
                "missing overlapping scoped receipt lifecycle");

        util::Sha256 hash;
        for (auto id : schedule_) number(hash, id);
        const auto digest = hash.finish();
        for (unsigned i = 0; i < 4; ++i)
            audit_.observe({0, 21, i, 0, schedule_.size(), word_at(digest, i), trace::Kind::shared, 0});
        return {logical_events_, schedule_.size(), 3, static_cast<unsigned>(vm_.peak_pending_requests()), responses_,
                1, cancellations_, digest};
    }

private:
    struct Entry {
        std::optional<Registry::Key> key;
        std::optional<Registry::Receipt> pending;
        std::optional<Registry::Receipt> final;
    };

    Audit& audit_;
    std::vector<std::uint64_t> schedule_;
    std::uint64_t logical_events_ = 0;
    const std::vector<std::uint8_t> modes_;
    nvm::Execution vm_;
    Registry::Clock::time_point clock_{};
    Registry routes_;
    std::array<Kind, 3> operations_{};
    std::array<Entry, 3> slots_{};
    unsigned responses_ = 0, cancellations_ = 0;
    bool completed_ = false;

    nvm::RunLimits limits() {
        nvm::RunLimits out;
        out.tier = 0;
        out.jit = jit::Mode::Off;
        out.tier_check_off = "typed scoped App replay fixture";
        out.max_steps = step_limit;
        out.max_tasks = 4;
        out.max_pending_requests = 4;
        out.max_heap_cells = 65'536;
        out.host_modes = &modes_;
        out.host_scope_tracking = true;
        out.observer = this;
        out.schedule = &schedule_;
        return out;
    }

    void event(const nvm::TaskEvent& event) override {
        using Native = nvm::TaskEvent::Kind;
        trace::SchedulerEvent kind;
        switch (event.kind) {
        case Native::Spawn: kind = trace::SchedulerEvent::spawn; break;
        case Native::Start: kind = trace::SchedulerEvent::start; break;
        case Native::Park: kind = trace::SchedulerEvent::park; break;
        case Native::Wake: kind = trace::SchedulerEvent::wake; break;
        case Native::Finish: kind = trace::SchedulerEvent::finish; break;
        case Native::Cancel: kind = trace::SchedulerEvent::cancel_scope; break;
        case Native::HostRequest:
        case Native::HostCompletion:
            return; // Dedicated authoritative receipt events cover these.
        default: invalid("unsupported scoped App scheduler observation");
        }
        audit_.observe({event.task, static_cast<unsigned>(kind), logical_events_++, event.other, event.tick,
                        0, trace::Kind::scheduler, 0});
    }

    void enqueue(unsigned index) {
        require(!slots_[index].key, "logical request already admitted");
        slots_[index].key = routes_.enqueue(targets[index], clock_ + deadlines[index]);
        require(slots_[index].key.has_value(), "failed exact isolated request admission");
        audit_.observe({0, 20, index + 1, 0, static_cast<std::uint64_t>(deadlines[index].count()),
                        vm_.tick(), trace::Kind::spawn, 0});
    }

    unsigned index_of(Registry::Key key) const {
        for (unsigned i = 0; i < slots_.size(); ++i) {
            if (slots_[i].key == key) return i;
        }
        invalid("receipt lacks a current logical request");
    }

    void receipt(unsigned index, const Registry::Receipt& value, Stage stage, Code code) {
        require(slots_[index].key == value.request && vm_.tick() <= step_limit,
                "receipt owner or step bound changed");
        audit_.observe({value.owner.task, static_cast<unsigned>(call_kind(value.kind)), value.sequence,
                        value.owner.scope, index + 1, (vm_.tick() << 8) | static_cast<unsigned>(code),
                        trace::Kind::scoped_receipt, static_cast<std::uint8_t>(stage)});
    }

    bool pending(unsigned index, Kind kind) const {
        return slots_[index].pending && slots_[index].pending->kind == kind;
    }

    void settle(unsigned index) {
        auto& slot = slots_[index];
        require(slot.pending.has_value(), "no exact pending scoped effect");
        const auto expected = *slot.pending;
        require(routes_.settle(expected), "stale or rejected scoped effect");
        receipt(index, expected, Stage::delivered, Code::none);
        slot.pending.reset();
        if (expected.kind == Kind::Respond) slot.final = expected;
    }

    void step() {
        const auto event = vm_.advance_slice(1);
        if (!event) return;
        switch (event->kind) {
        case nvm::Event::Kind::HostRequest: {
            require(event->request.import < operations_.size() && event->overlapping && !event->started &&
                    vm_.scoped_host_request_scope(event->task, event->request.sequence) != 0,
                    "host request missed structured scope authority");
            const auto kind = operations_[event->request.import];
            const auto& args = event->request.arguments;
            std::optional<Registry::Receipt> value;
            switch (kind) {
            case Kind::Assign:
                require(args.empty(), "invalid scoped assign arguments");
                value = routes_.assign(*event);
                break;
            case Kind::Permit:
                require(args.size() == 1, "invalid scoped permit arguments");
                value = routes_.permit(*event, args[0].bits);
                break;
            case Kind::Respond:
                require(args.size() == 3 && args[1].bits == 200 && args[2].bytes.size() <= 32,
                        "unrepresented scoped response intent");
                value = routes_.respond(*event, args[0].bits, static_cast<std::uint32_t>(args[1].bits), args[2].bytes);
                break;
            case Kind::Lookup: break; // Not in this profile; refused below.
            }
            require(value && value->owner.task == event->task && value->sequence == event->request.sequence &&
                    value->owner.scope == vm_.scoped_host_request_scope(event->task, event->request.sequence),
                    "unrecognized authoritative scoped request");
            const auto index = index_of(value->request);
            require(!slots_[index].pending && (kind == Kind::Assign || args[0].bits == index + 1),
                    "request token or receipt storage crossed logical owner");
            slots_[index].pending = *value;
            receipt(index, *value, Stage::issued, Code::none);
            if (kind == Kind::Respond) {
                require(!routes_.take(value->request), "reply published before scope completion");
                util::Sha256 digest;
                number(digest, args[1].bits);
                digest.update(args[2].bytes);
                const auto bytes = digest.finish();
                for (unsigned i = 0; i < 4; ++i) {
                    audit_.observe({event->task, 22, value->sequence, value->owner.scope, i, word_at(bytes, i),
                                    trace::Kind::intent, 0});
                }
                settle(index);
                ++responses_;
            }
            return;
        }
        case nvm::Event::Kind::Cancel: {
            auto& slot = slots_[0];
            require(slot.pending && slot.pending->kind == Kind::Permit &&
                    slot.pending->sequence == event->sequence && clock_.time_since_epoch() == deadlines[0] &&
                    routes_.cancellation_event(*event), "unexpected scoped cancellation receipt");
            receipt(0, *slot.pending, Stage::cancelled, Code::cancelled);
            slot.final = slot.pending;
            slot.pending.reset();
            ++cancellations_;
            return;
        }
        case nvm::Event::Kind::Poll:
        case nvm::Event::Kind::Waiting:
            require(!event->timer, "VM timer outside synthetic scoped App profile");
            return;
        case nvm::Event::Kind::Completed:
            require(event->status == 0, "scoped App execution failed");
            completed_ = true;
            return;
        case nvm::Event::Kind::Trapped:
            invalid("scoped App execution trapped; capture incomplete");
        }
    }

    template<typename Predicate> void until(Predicate predicate) {
        for (unsigned slice = 0; slice < step_limit; ++slice) {
            if (predicate()) return;
            require(!completed_, "scoped App terminal event preceded required receipt");
            step();
        }
        invalid("scoped App logical progress bound exceeded");
    }

    void finish(unsigned index, std::optional<std::string_view> body) {
        std::optional<Registry::Outcome> outcome;
        until([&] {
            outcome = routes_.take(*slots_[index].key);
            return outcome.has_value();
        });
        const auto last = slots_[index].final;
        require(last && !vm_.scoped_host_task_live(last->owner.task, last->owner.scope),
                "scoped result published before its owner finished");
        if (body) {
            require(outcome->result == Registry::Result::Response && outcome->response &&
                    outcome->response->status == 200 && outcome->response->body == *body,
                    "response changed logical request or shared state");
        } else {
            require(outcome->result == Registry::Result::Timeout && !outcome->response,
                    "timed-out request published a response");
        }
        receipt(index, *last, Stage::retired, body ? Code::response : Code::timeout);
    }
};

nvr::Image load(std::span<const std::uint8_t> image) {
    nvr::LoadLimits limits;
    limits.max_image_bytes = image_limit;
    return nvr::load(image, limits);
}

} // namespace

Capture record(std::span<const std::uint8_t> bytes, std::size_t capacity) {
    trace::Journal journal(manifest(bytes, capacity), capacity);
    const auto image = load(bytes);
    Audit audit(journal, capacity);
    const auto report = Driver(image, audit).run();
    audit.release_unused();
    require(journal.finish(0), "scoped App capture incomplete");
    return {report, journal.encode()};
}

Report replay(std::span<const std::uint8_t> bytes, std::span<const std::uint8_t> encoded, std::size_t capacity) {
    trace::Gate gate(encoded, manifest(bytes, capacity), capacity);
    const auto image = load(bytes);
    Audit audit(gate);
    const auto report = Driver(image, audit).run();
    require(gate.finish(0).status == trace::GateStatus::complete, "scoped App archive has unconsumed records");
    return report;
}

} // namespace neura::server::scoped_app_replay
