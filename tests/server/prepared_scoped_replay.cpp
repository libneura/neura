#include "nvm/parallel_trace.hpp"
#include "nvm/reactor_wakeup.hpp"
#include "project/lock.hpp"
#include "server/bodyless_app_exchange.hpp"
#include "server/prepared_mux_worker.hpp"
#include "server/scoped_app_registry.hpp"
#include "server/worker_mux.hpp"
#include "util/sha256.hpp"

#include <fstream>
#include <iostream>
#include <poll.h>
#include <sys/wait.h>

namespace {
using namespace neura;
using namespace std::chrono_literals;
namespace sw = server::worker;
namespace tr = nvm::parallel_trace;
using Routes = server::ScopedAppRegistry;
using Kind = Routes::Receipt::Kind;
constexpr std::size_t capacity = 512, max_capture = 32 * 1024;
constexpr unsigned max_turns = 4096;
constexpr sw::MuxLimits wire_limits{3, 2048, 6144, 8, 24, 2, 1024};
constexpr std::array targets{"/?held", "/?peer", "/?late", "/?trap"};
constexpr unsigned held = 0, peer = 1, late = 2, trap = 3;
constexpr std::uint64_t virtual_grant = 0x44594e35U;

void check(bool condition, std::string_view reason) {
    if (!condition) throw tr::InvalidCapture(std::string(reason));
}

struct Request {
    unsigned target = 0, ms = 0;
    bool abort = false;
};

nvm::ServerRequest wire_request(unsigned target) {
    nvm::ServerRequest request;
    request.request_id = "synthetic";
    request.method = "GET";
    request.target = targets.at(target);
    request.peer = "127.0.0.1";
    request.scheme = "http";
    return request;
}

using Packet = std::vector<std::uint8_t>;
using Batch = std::vector<Packet>;

// Both ends validate precisely the same fixture wire profile. The grant marker
// below is part of this synthetic dialogue ONLY; it is not a MuxClock grant.
std::vector<Request> plan(const Batch& batch, std::size_t count) {
    check(count >= 2 && count <= 3 && batch.size() >= count * 2 && batch.size() <= count * 2 + 1, "wrong synthetic ingress count");
    constexpr auto dir = sw::Direction::HostToWorker;
    sw::WorkerMux protocol(wire_limits);
    std::vector<Request> requests;
    for (const auto& bytes : batch) {
        const auto packet = sw::decode_mux(bytes, dir);
        check(packet && packet->key.generation == 1 && packet->key.slot < count &&
              protocol.accept(bytes, dir) == sw::MuxResult::Accepted && protocol.pop(packet->key, dir).has_value(),
              "invalid bounded dynamic App ingress");
        const auto i = packet->key.slot;
        if (packet->kind == sw::FrameKind::Assign) {
            const auto request = sw::decode_assign(packet->body);
            check(i == requests.size() && packet->deadline && packet->deadline->time_device == virtual_grant &&
                  packet->deadline->time_inode == 1 && packet->deadline->bound_ns >= 1 &&
                  packet->deadline->bound_ns <= 400 && request && server::BodylessAppExchange::supported(*request),
                  "unrepresented synthetic ingress");
            const auto found = std::ranges::find(targets, request->target);
            check(found != targets.end(), "target data not permitted in diagnostic capture");
            const auto target = static_cast<unsigned>(found - targets.begin());
            check(sw::encode_assign(wire_request(target)) == Packet(packet->body.begin(), packet->body.end()),
                  "nonfixture request fields are not recorded");
            requests.push_back({target, static_cast<unsigned>(packet->deadline->bound_ns), false});
        } else if (packet->kind == sw::FrameKind::BodyEnd) {
            check(i < requests.size() && packet->sequence == 1 && packet->body.empty(), "bodyless frame required");
        } else {
            check(packet->kind == sw::FrameKind::Cancel && i < requests.size() && packet->sequence == 2 &&
                  packet->body.empty() && requests[i].target == held && !requests[i].abort,
                  "unsupported fixture cancellation");
            requests[i].abort = true;
        }
    }
    // Explicit frame cardinality rules; protocol accepts an Assign without a BodyEnd,
    // but the recording profile does not.
    for (unsigned i = 0; i < count; ++i) {
        check(std::ranges::count_if(batch, [&](const auto& bytes) {
            const auto packet = *sw::decode_mux(bytes, dir);
            return packet.key.slot == i && packet.kind == sw::FrameKind::BodyEnd;
        }) == 1, "missing synthetic BodyEnd");
    }
    check(requests.size() == count && std::ranges::count(requests, held, &Request::target) == 1,
          "unexpected request plan");
    const auto other = requests[0].target == held ? requests[1].target : requests[0].target;
    check((count == 2 && other == trap) || (count == 3 && other == peer && requests[2].target == late),
          "unsupported profile operation or order");
    return requests;
}

tr::Manifest manifest(std::string_view image_digest, const Batch& batch) {
    util::Sha256 hash;
    hash.update("prepared Linux NWM2 dynamic App synthetic archive 1; exact approved image; tier0; 3 slots; zero live effects");
    hash.update(image_digest);
    for (const auto& packet : batch) hash.update(packet);
    return hash.finish();
}

class Audit {
public:
    explicit Audit(tr::Journal& journal) {
        tickets_.reserve(capacity);
        for (std::size_t i = 0; i < capacity; ++i) {
            auto ticket = journal.reserve();
            check(ticket.has_value(), "could not reserve before prepared capture");
            tickets_.push_back(std::move(*ticket));
        }
    }
    explicit Audit(tr::Gate& gate) : gate_(&gate) {}

    void emit(tr::Operation op) {
        if (gate_) {
            const auto decision = gate_->commit(op);
            check(decision.status == tr::GateStatus::committed,
                  "prepared App replay divergence at event " + std::to_string(decision.sequence));
        } else {
            check(used_ < tickets_.size() && tickets_[used_].commit([&]() noexcept { return op; }),
                  "incomplete prepared capture");
        }
        ++used_;
    }
    void release() { tickets_.clear(); }
private:
    tr::Gate* gate_ = nullptr;
    std::vector<tr::Journal::Ticket> tickets_;
    std::size_t used_ = 0;
};

class Signature final : public nvm::HostService {
public:
    explicit Signature(nvm::HostSignature sig) : sig_(std::move(sig)) {}
    const nvm::HostSignature& signature() const override { return sig_; }
    nvm::HostCompletion invoke(const nvm::HostRequest&) override {
        throw std::logic_error("no live provider in the prepared replay profile");
    }
private:
    nvm::HostSignature sig_;
};

std::array<Kind, 3> approved_imports(const nvr::Image& image) {
    const nvm::HostType u64{nvr::TypeKind::Unsigned, 64}, u32{nvr::TypeKind::Unsigned, 32}, text{nvr::TypeKind::Text};
    check(image.imports.size() == 3 && image.transferable_layouts && !image.native_library && image.callbacks.empty(),
          "unsupported prepared typed image");
    using Op = nvr::SchedulerOp;
    for (const auto& function : image.functions) for (const auto& block : function.blocks)
        for (const auto& exit : block.exits) if (exit.kind == nvr::ExitKind::Scheduler &&
            (nvr::is_request_operation(exit.scheduler) || exit.scheduler == Op::TimerOpen ||
             exit.scheduler == Op::TimerWait || exit.scheduler == Op::ScopeSetDeadline || exit.scheduler == Op::Select ||
             exit.scheduler == Op::ParallelStart || exit.scheduler == Op::ParallelFinish))
            throw tr::InvalidCapture("unsupported effect or clock in prepared typed image");
    Signature assign({"neura.service.scoped.receive", 1, {}, {nvr::TypeKind::Object, {u64, text}}, u32});
    Signature permit({"neura.service.scoped.permit", 1, {u64}, {}, u32});
    Signature respond({"neura.service.scoped.respond", 1, {u64, u32, text}, {}, u32});
    nvm::HostRegistry registry;
    registry.add(assign); registry.add(permit); registry.add(respond);
    const auto bound = nvm::bind(image, registry);
    std::array<Kind, 3> kinds;
    for (unsigned i = 0; i < kinds.size(); ++i) {
        const auto* service = bound.services.at(i);
        kinds[i] = service == &assign ? Kind::Assign : service == &permit ? Kind::Permit : Kind::Respond;
    }
    for (auto kind : {Kind::Assign, Kind::Permit, Kind::Respond})
        check(std::ranges::count(kinds, kind) == 1, "scoped import missing");
    return kinds;
}

enum Site : std::uint64_t { admit = 40, receipt_assign, receipt_permit, receipt_respond, end_scope,
                            deadline, abort_request, vm_end, body_hash, dispatch_hash, drain, cancel_wait };
enum Phase : std::uint8_t { issued, committed, revoked };

class Driver final : private nvm::TaskObserver {
    struct Entry {
        std::optional<Routes::Key> key;
        std::optional<Routes::Receipt> pending, last;
    };

public:
    Driver(const nvr::Image& image, const std::vector<Request>& input, Audit& audit)
        : input_(input), audit_(audit), kinds_(approved_imports(image)), vm_(image, std::span<const std::string>{}, limits()),
          routes_(vm_, 3, {[](const void* clock) noexcept { return *static_cast<const Routes::Clock::time_point*>(clock); },
                           &clock_}) {}

    std::uint64_t run() {
        until([&] { return waiting_.size() == 2; });
        enqueue(0); enqueue(1);
        for (unsigned i = 0; i < 2; ++i) {
            const auto receipt = routes_.assign(waiting_.at(i));
            check(receipt.has_value(), "approved ingress did not obtain a scoped request");
            issue(*receipt);
            deliver(i);
        }
        waiting_.clear();
        until([&] { return pending(0, Kind::Permit) && pending(1, Kind::Permit); });
        check(entries_[0].pending->owner.task != entries_[1].pending->owner.task &&
              entries_[0].pending->owner.scope != entries_[1].pending->owner.scope && vm_.peak_pending_requests() == 2,
              "concurrent scoped receipts were not independent");
        const unsigned slow = input_[0].target == held ? 0 : 1, fast = 1 - slow;
        if (input_.size() == 2) {
            deliver(fast);
            until([&] { return failed_; });
            check(replies_ == 1 && input_[fast].target == trap, "fault was not after exactly one staged response");
            check(retire(fast, Routes::Result::Fault), "fault did not discard acknowledged reply");
            check(retire(slow, Routes::Result::Fault), "fault did not discard peer receipt");
        } else {
            deliver(fast);
            const auto publish_peer = [&] {
                while (!retire(fast, Routes::Result::Response, "peer:11")) turn();
            };
            const bool peer_first = input_[slow].ms % 2 != 0;
            if (peer_first) publish_peer();
            if (input_[slow].abort) {
                check(routes_.cancel(*entries_[slow].key), "explicit scoped cancellation refused");
                note(abort_request, slow + 1, 0);
            } else {
                clock_ += std::chrono::milliseconds(input_[slow].ms);
                routes_.expire();
                note(deadline, slow + 1, input_[slow].ms);
            }
            const auto stale = *entries_[slow].pending;
            check(!routes_.settle(stale) && !vm_.scoped_host_request_scope(stale.owner.task, stale.sequence),
                  "obsolete scoped receipt became actionable");
            const auto reason = input_[slow].abort ? Routes::Result::Cancelled : Routes::Result::Timeout;
            while (!retire(slow, reason)) turn();
            if (!peer_first) publish_peer();
            check(cancels_ == 1, "missing exact VM cancellation");
            enqueue(2);
            until([&] { return !waiting_.empty(); });
            const auto assignment = routes_.assign(waiting_.front());
            check(assignment.has_value(), "next actual request scope did not obtain ingress");
            waiting_.erase(waiting_.begin());
            issue(*assignment); deliver(2);
            until([&] { return pending(2, Kind::Permit); });
            deliver(2);
            while (!retire(2, Routes::Result::Response, "late:12")) turn();
            routes_.begin_drain(clock_);
            draining_ = true;
            note(drain, 0, 0);
            for (const auto& wait : waiting_) decline(wait);
            waiting_.clear();
            until([&] { return completed_; });
            check(replies_ == 2 && !failed_, "unexpected normal scoped termination");
        }
        util::Sha256 hash;
        for (auto task : schedule_) add(hash, task);
        digest(dispatch_hash, schedule_.size(), 0, 0, hash.finish());
        return failed_ ? 2 : 1;
    }

private:
    static void add(util::Sha256& hash, std::uint64_t number) {
        std::array<std::uint8_t, 8> bytes;
        for (auto& byte : bytes) { byte = static_cast<std::uint8_t>(number); number >>= 8; }
        hash.update(bytes);
    }
    void digest(Site site, std::uint64_t occurrence, std::uint64_t task, std::uint64_t scope, const tr::Manifest& hash) {
        for (unsigned i = 0; i < 4; ++i)
            audit_.emit({task, site, occurrence, scope, i, sw::mux::read_le(std::span(hash).subspan(8 * i, 8)), tr::Kind::shared, 0});
    }
    void note(Site site, std::uint64_t input, std::uint64_t result) {
        audit_.emit({0, site, sequence_++, 0, input, result, tr::Kind::shared, 0});
    }
    nvm::RunLimits limits() {
        nvm::RunLimits l;
        l.tier = 0; l.jit = jit::Mode::Off; l.tier_check_off = "isolated synthetic prepared scoped replay";
        l.host_scope_tracking = true; l.host_modes = &modes_; l.max_steps = 100'000;
        l.max_frames = 256; l.max_heap_cells = 65'536; l.max_tasks = 8; l.max_pending_requests = 2;
        l.max_queued_messages = 16; l.observer = this; l.schedule = &schedule_;
        return l;
    }
    void event(const nvm::TaskEvent& event) override {
        using Native = nvm::TaskEvent::Kind;
        using Logical = tr::SchedulerEvent;
        Logical kind;
        switch (event.kind) {
        case Native::Spawn: kind = Logical::spawn; break;
        case Native::Start: kind = Logical::start; break;
        case Native::Park: kind = Logical::park; break;
        case Native::Wake: kind = Logical::wake; break;
        case Native::Finish: kind = Logical::finish; break;
        case Native::Cancel: kind = Logical::cancel_scope; break;
        case Native::HostRequest:
        case Native::HostCompletion: return;
        default: throw tr::InvalidCapture("unrepresented prepared scheduler event");
        }
        audit_.emit({event.task, static_cast<unsigned>(kind), sequence_++, event.other, event.tick, 0, tr::Kind::scheduler, 0});
    }
    void enqueue(unsigned i) {
        entries_[i].key = routes_.enqueue(targets.at(input_.at(i).target), clock_ + std::chrono::milliseconds(input_[i].ms));
        check(entries_[i].key.has_value(), "synthetic scoped ingress refused");
        note(admit, i + 1, input_[i].ms);
    }
    unsigned owner(Routes::Key key) const {
        for (unsigned i = 0; i < entries_.size(); ++i) if (entries_[i].key == key) return i;
        throw tr::InvalidCapture("no exact logical owner of scoped receipt");
    }
    void receipt(const Routes::Receipt& r, Phase phase) {
        audit_.emit({r.owner.task, receipt_assign + static_cast<unsigned>(r.kind), r.sequence,
                     r.owner.scope, owner(r.request) + 1, vm_.tick(), tr::Kind::shared, phase});
    }
    void issue(const Routes::Receipt& r) {
        const auto i = owner(r.request);
        check(!entries_[i].pending && r.owner.scope == vm_.scoped_host_request_scope(r.owner.task, r.sequence),
              "logical receipt has stale scope or sequence");
        entries_[i].pending = r;
        receipt(r, issued);
    }
    bool pending(unsigned i, Kind kind) const { return entries_[i].pending && entries_[i].pending->kind == kind; }
    void deliver(unsigned i) {
        auto& entry = entries_.at(i);
        check(entry.pending && routes_.settle(*entry.pending), "invalid virtual scoped outcome");
        receipt(*entry.pending, committed);
        entry.last = std::exchange(entry.pending, {});
    }
    void decline(const nvm::Event& wait) {
        const auto scope = vm_.scoped_host_request_scope(wait.task, wait.request.sequence);
        check(scope != 0, "drain refused stale receive");
        audit_.emit({wait.task, cancel_wait, wait.request.sequence, scope, 0, vm_.tick(), tr::Kind::shared, 0});
        vm_.deliver(wait.request.sequence, nvm::HostCompletion::failed({nvm::host_error::cancelled, {}, {}}));
    }
    bool retire(unsigned i, Routes::Result result, std::string_view body = {}) {
        auto& entry = entries_.at(i);
        const auto outcome = routes_.take(*entry.key);
        if (!outcome) return false;
        const auto last = entry.pending ? entry.pending : entry.last;
        check(last && outcome->result == result && !vm_.scoped_host_task_live(last->owner.task, last->owner.scope),
              "terminal outcome did not match its scoped owner");
        check(result == Routes::Result::Response ? outcome->response && outcome->response->status == 200 &&
              outcome->response->body == body : !outcome->response, "buffered reply escaped cancellation or fault");
        audit_.emit({last->owner.task, end_scope, last->sequence, last->owner.scope, i + 1,
                     (vm_.tick() << 8) | static_cast<unsigned>(result), tr::Kind::shared, 0});
        entry = {};
        return true;
    }
    template<class Predicate> void until(Predicate ready) {
        while (!ready()) turn();
    }
    void turn() {
        check(!failed_ && !completed_ && turns_++ < max_turns, "unfulfilled prepared replay progress");
        const auto event = vm_.advance_slice(1);
        if (!event) return;
        switch (event->kind) {
        case nvm::Event::Kind::HostRequest: {
            check(event->overlapping && !event->started && vm_.scoped_host_request_scope(event->task, event->request.sequence),
                  "unauthorized live effect in prepared replay");
            const auto& args = event->request.arguments;
            switch (kinds_.at(event->request.import)) {
            case Kind::Assign:
                check(args.empty() && waiting_.size() < 2, "unrepresented dynamic lane");
                if (draining_) decline(*event); else waiting_.push_back(*event);
                break;
            case Kind::Permit: {
                check(args.size() == 1, "invalid permit signature");
                const auto route = routes_.permit(*event, args[0].bits);
                check(route && owner(route->request) + 1 == args[0].bits, "permit crossed logical request");
                issue(*route);
                break;
            }
            case Kind::Respond: {
                check(args.size() == 3 && args[1].bits == 200 && args[0].bits > 0 && args[0].bits <= input_.size(),
                      "unrepresented staged response");
                const auto target = input_.at(args[0].bits - 1).target;
                const auto expected = target == peer ? "peer:11" : target == late ? "late:12"
                                    : target == trap ? "trap:11" : "";
                check(target != held && args[2].bytes == expected, "arbitrary response data is not captured");
                const auto route = routes_.respond(*event, args[0].bits, 200, args[2].bytes);
                check(route && owner(route->request) + 1 == args[0].bits && !routes_.take(route->request),
                      "staged response leaked before structured scope end");
                issue(*route);
                util::Sha256 hash;
                hash.update(args[2].bytes);
                digest(body_hash, route->sequence, route->owner.task, route->owner.scope, hash.finish());
                ++replies_;
                deliver(owner(route->request));
                break;
            }
            }
            break;
        }
        case nvm::Event::Kind::Cancel: {
            const auto it = std::ranges::find_if(entries_, [&](auto& entry) {
                return entry.pending && entry.pending->sequence == event->sequence;
            });
            check(it != entries_.end() && it->pending->kind == Kind::Permit && routes_.cancellation_event(*event),
                  "unexpected scoped cancellation completion");
            receipt(*it->pending, revoked);
            it->last = std::exchange(it->pending, {});
            ++cancels_;
            break;
        }
        case nvm::Event::Kind::Poll:
        case nvm::Event::Kind::Waiting: check(!event->timer, "unrepresented VM timer"); break;
        case nvm::Event::Kind::Completed: check(event->status == 0, "prepared App failed"); completed_ = true; note(vm_end, 0, vm_.tick()); break;
        case nvm::Event::Kind::Trapped: {
            const auto status = nvm::exit_status(event->trap);
            check(status == 136, "only expected fixture arithmetic trap is representable");
            failed_ = true;
            note(vm_end, status, vm_.tick());
            break;
        }
        }
    }

    const std::vector<Request>& input_;
    Audit& audit_;
    const std::array<Kind, 3> kinds_;
    const std::vector<std::uint8_t> modes_{2, 2, 2};
    std::vector<std::uint64_t> schedule_;
    nvm::Execution vm_;
    Routes::Clock::time_point clock_{};
    Routes routes_;
    std::array<Entry, 3> entries_{};
    std::vector<nvm::Event> waiting_;
    std::uint64_t sequence_ = 0;
    unsigned turns_ = 0, replies_ = 0, cancels_ = 0;
    bool draining_ = false, completed_ = false, failed_ = false;
};

struct Socket {
    explicit Socket(int fd) : fd(fd) {}
    ~Socket() { platform::close_socket(fd); }
    Socket(const Socket&) = delete;
    const int fd;
};

// Dedicated authenticated test stream with a bounded transfer deadline. These
// methods belong only to the capture harness; Driver cannot reach them.
template<bool Write, class Bytes>
void transfer(int fd, Bytes bytes, sw::Clock::time_point end) {
    while (!bytes.empty() && sw::Clock::now() < end) {
        ssize_t n;
        if constexpr (Write) n = ::send(fd, bytes.data(), bytes.size(), MSG_DONTWAIT | MSG_NOSIGNAL);
        else n = ::recv(fd, bytes.data(), bytes.size(), MSG_DONTWAIT);
        if (n > 0) { bytes = bytes.subspan(static_cast<std::size_t>(n)); continue; }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            pollfd p{fd, static_cast<short>(Write ? POLLOUT : POLLIN), 0};
            check(::poll(&p, 1, 10) >= 0 || errno == EINTR, "prepared fixture socket error");
            continue;
        }
        throw tr::InvalidCapture("prepared fixture transport ended before terminal capture");
    }
    check(bytes.empty(), "prepared fixture transport deadline");
}

void send_blob(int fd, std::span<const std::uint8_t> bytes, sw::Clock::time_point end) {
    check(bytes.size() <= max_capture, "diagnostic transfer bound");
    std::vector<std::uint8_t> header;
    sw::mux::append_le(header, bytes.size(), 4);
    transfer<true>(fd, std::span<const std::uint8_t>(header), end);
    transfer<true>(fd, bytes, end);
}

Packet receive_blob(int fd, std::size_t size_limit, sw::Clock::time_point end) {
    std::array<std::uint8_t, 4> header;
    transfer<false>(fd, std::span<std::uint8_t>(header), end);
    const auto size = sw::mux::read_le(header);
    check(size && size <= size_limit, "wrong bounded diagnostic length");
    Packet packet(static_cast<std::size_t>(size));
    transfer<false>(fd, std::span<std::uint8_t>(packet), end);
    return packet;
}

class PreparedCapture final : public sw::PreparedScopedFixture {
public:
    PreparedCapture(int fd, std::shared_ptr<const nvr::Image> image, unsigned count, std::string_view hash)
        : socket_(fd), image_(std::move(image)), count_(count), hash_(hash) {}
    int wake_descriptor() const override { return wake_.watch().descriptor(); }
    void check_ready(sw::Clock::time_point end) override {
        (void)approved_imports(*image_);
        check(sw::Clock::now() < end && (count_ == 2 || count_ == 3), "invalid prepared synthetic fixture");
    }
    bool run(sw::Clock::time_point end) override {
        const auto n = receive_blob(socket_.fd, 1, end).at(0);
        check(n >= count_ * 2 && n <= count_ * 2 + 1, "wrong synthetic packet count");
        Batch batch;
        for (unsigned i = 0; i < n; ++i) batch.push_back(receive_blob(socket_.fd, 1024, end));
        const auto requests = plan(batch, count_);
        tr::Journal journal(manifest(hash_, batch), capacity);
        Audit audit(journal);
        const auto outcome = Driver(*image_, requests, audit).run();
        audit.release();
        check(journal.finish(outcome), "prepared capture did not finish");
        send_blob(socket_.fd, journal.encode(), end);
        // A legally observed guest fault is a successful fixture capture,
        // not successful service work. Unsupported/capture faults emit none.
        return true;
    }
private:
    Socket socket_;
    nvm::ReactorWakeup wake_{1};
    const std::shared_ptr<const nvr::Image> image_;
    const unsigned count_;
    const std::string_view hash_;
};

std::string_view approved_digest;
std::unique_ptr<sw::PreparedScopedFixture> child(int fd, std::shared_ptr<const nvr::Image> image, std::size_t requests) {
    return std::make_unique<PreparedCapture>(fd, std::move(image), requests, approved_digest);
}

Batch packets(bool reverse, bool fault, bool cancel, unsigned ms) {
    const std::vector requests = fault ? std::vector{held, trap} : std::vector{held, peer, late};
    Batch result;
    for (unsigned i = 0; i < requests.size(); ++i) {
        const auto target = requests[reverse && i < 2 ? 1 - i : i];
        const sw::MuxKey key{i, 1};
        const auto who = sw::Direction::HostToWorker;
        const auto body = sw::encode_assign(wire_request(target));
        const sw::MuxDeadline grant{target == held ? ms : 400, virtual_grant, 1};
        result.push_back(sw::encode_mux({key, who, 0, sw::FrameKind::Assign, body, grant}));
        result.push_back(sw::encode_mux({key, who, 1, sw::FrameKind::BodyEnd, {}}));
        if (cancel && target == held) result.push_back(sw::encode_mux({key, who, 2, sw::FrameKind::Cancel, {}}));
    }
    return result;
}

Packet capture(const sw::PreparedMuxImage& approved, Batch const& batch, unsigned count) {
    auto process = sw::PreparedMuxProcess::start_scoped_fixture("/proc/self/exe", approved, count, sw::Clock::now() + 3s);
    const auto pid = process.pid();
    Socket socket(process.release_socket());
    const auto end = sw::Clock::now() + 2s;
    send_blob(socket.fd, std::array{static_cast<std::uint8_t>(batch.size())}, end);
    for (const auto& packet : batch) send_blob(socket.fd, packet, end);
    auto trace = receive_blob(socket.fd, max_capture, end);
    check(process.reap_until(end) && ::waitpid(pid, nullptr, WNOHANG) == -1 && errno == ECHILD,
          "prepared capture child was not reaped");
    return trace;
}

void replay(const nvr::Image& image, const Batch& batch, unsigned count, std::span<const std::uint8_t> bytes,
            std::string_view digest, bool fault) {
    const auto requests = plan(batch, count);
    tr::Gate gate(bytes, manifest(digest, batch), capacity);
    Audit audit(gate);
    const auto result = Driver(image, requests, audit).run(); // never starts any worker or touches transport
    check(result == (fault ? 2 : 1) && gate.finish(result).status == tr::GateStatus::complete,
          "prepared replay did not consume the exact legal execution");
}

Packet encode(const tr::Capture& trace) {
    tr::Journal out(trace.manifest, capacity);
    for (const auto& event : trace.events) {
        auto credit = out.reserve();
        check(credit && credit->commit([&]() noexcept { return event.operation; }), "test archive overflow");
    }
    check(out.finish(trace.outcome), "could not finish negative fixture");
    return out.encode();
}

template<class F> void rejects(F action) {
    try { action(); }
    catch (const tr::InvalidCapture&) { return; }
    throw std::logic_error("altered prepared replay was accepted");
}

void negatives(const nvr::Image& image, const Batch& batch, unsigned count, const Packet& archive,
               std::string_view digest, bool fault) {
    const auto trace = tr::decode(archive, manifest(digest, batch), capacity);
    const auto verify = [&](const Packet& bytes) { replay(image, batch, count, bytes, digest, fault); };
    const auto iter = std::ranges::find_if(trace.events, [](const auto& event) {
        return event.operation.kind == tr::Kind::shared && event.operation.site == receipt_permit &&
               event.operation.phase == issued;
    });
    check(iter != trace.events.end(), "negative fixture needs a real scoped permit");
    const auto index = iter - trace.events.begin();
    for (unsigned change = 0; change < 10; ++change) {
        auto altered = trace;
        auto& record = altered.events.at(static_cast<std::size_t>(index)).operation;
        switch (change) {
        case 0: ++record.object; break;
        case 1: ++record.task; break;
        case 2: ++record.occurrence; break;
        case 3: ++record.input; break;
        case 4: ++record.result; break;
        case 5: std::swap(altered.events[index], altered.events[index + 1]); break;
        case 6: altered.events.erase(altered.events.begin() + index); break;
        case 7: altered.outcome = fault ? 1 : 2; break;
        case 8: {
            auto terminal = std::ranges::find_if(altered.events, [](const auto& event) {
                return event.operation.kind == tr::Kind::shared && event.operation.site == end_scope;
            });
            check(terminal != altered.events.end(), "missing typed disposition");
            terminal->operation.result ^= 1;
            break;
        }
        case 9: altered.events.pop_back(); break;
        }
        const auto bytes = encode(altered);
        rejects([&] { verify(bytes); });
    }
    rejects([&] { replay(image, batch, count, std::span(archive).first(archive.size() - 1), digest, fault); });
    std::string wrong(digest);
    wrong.front() = wrong.front() == 'x' ? 'y' : 'x';
    rejects([&] { replay(image, batch, count, archive, wrong, fault); });
}
} // namespace

int main(int argc, char** argv) try {
    if (argc >= 3 && std::string_view(argv[1]) == sw::PreparedMuxProcess::command) {
        approved_digest = argv[2]; // startup independently checks sealed image against this digest
        return sw::run_prepared_scoped_fixture(argc, argv, child);
    }
    check(argc == 2, "expected SDK-compiled dynamic scoped App image");
    if (!sw::PreparedMuxProcess::spawn_supported()) {
        std::cout << "prepared synthetic captures unavailable with this kernel build\n";
        return 77;
    }
    std::ifstream file(argv[1], std::ios::binary);
    check(file.good(), "missing SDK dynamic scoped App image");
    Packet bytes((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>{});
    util::Sha256 hash;
    hash.update(bytes);
    const auto sum = hash.finish();
    const auto digest = project::Sha256Digest::from_bytes(sum);
    const auto approved = sw::PreparedMuxImage::pin(argv[1], sum);
    const auto image = nvr::load(bytes);
    // Unrepresented ingress is refused by the isolated process, not sanitized
    // into a valid request. These are synthetic fixtures, not captured headers.
    {
        auto invalid = packets(false, false, false, 17);
        auto request = wire_request(held);
        request.headers.emplace_back("accept", "application/json");
        constexpr sw::MuxDeadline grant{17, virtual_grant, 1};
        invalid[0] = sw::encode_mux({{0, 1}, sw::Direction::HostToWorker, 0,
                                     sw::FrameKind::Assign, sw::encode_assign(request), grant});
        rejects([&] { (void)capture(approved, invalid, 3); });
    }
    unsigned captures = 0, faults = 0, cancellations = 0, deadlines = 0, total_events = 0;
    for (bool reverse : {false, true}) {
        for (unsigned ms : {1, 17, 90, 211}) {
            for (unsigned profile = 0; profile < 3; ++profile) {
                const auto fault = profile == 2, cancel = profile == 1;
                const auto batch = packets(reverse, fault, cancel, ms);
                const auto count = fault ? 2u : 3u;
                const auto archive = capture(approved, batch, count);
                replay(image, batch, count, archive, digest.hex(), fault);
                const auto decoded = tr::decode(archive, manifest(digest.hex(), batch), capacity);
                total_events += decoded.events.size();
                if (ms == 17) {
                    negatives(image, batch, count, archive, digest.hex(), fault);
                    check(capture(approved, batch, count) == archive, "child PID/physical state leaked into archive");
                }
                ++captures;
                faults += fault;
                cancellations += cancel;
                deadlines += !fault && !cancel;
            }
        }
    }
    std::cout << "prepared dynamic App captures=" << captures << " events=" << total_events << " virtual deadlines="
              << deadlines << " cancellations=" << cancellations << " contained guest faults=" << faults
              << "; workerless replay, zero live effects\n";
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
