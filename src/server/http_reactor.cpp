#ifdef __linux__

#include "server/http_reactor.hpp"
#include "server/http_tcp_stream.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <deque>
#include <exception>
#include <list>
#include <mutex>
#include <optional>
#include <pthread.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace neura::server::http {
namespace {

using Clock = ConnectionClock;

class Descriptor {
public:
    explicit Descriptor(int descriptor, const char* what) : descriptor_(descriptor) {
        if (descriptor_ < 0) throw std::system_error(errno, std::generic_category(), what);
    }
    Descriptor(const Descriptor&) = delete;
    Descriptor& operator=(const Descriptor&) = delete;
    ~Descriptor() { ::close(descriptor_); }
    int get() const { return descriptor_; }

private:
    int descriptor_;
};

// The socket of a connection. Its waits give the loop away first (TcpStream);
// the wait after the last response is left to the loop.
class ReactorStream final : public TcpStream {
public:
    using TcpStream::TcpStream;
    void close_after_response() override { lingering_ = tcp_io::shutdown_writes(descriptor()); }
    bool lingering() const { return lingering_; }

private:
    bool lingering_ = false;
};

struct Connection {
    enum class State {
        Idle,      // Waiting for (the rest of) a head: in `idle`, until the head's deadline.
        Queued,    // A head is complete or rejected: in `ready`.
        Running,   // A thread serves it. The loop touches nothing but `registered`.
        Lingering, // Its last response is written: in `lingering`, reads are discarded.
    };

    Connection(AcceptedConnection from, const Reactor::Handler& handler, Clock::time_point now)
        : accepted(std::move(from)), peer(accepted.peer_address()), stream(accepted.release_socket()),
          session(accepted.limits(), now),
          respond([this, &handler](const RequestHead& head, RequestBody& body, ResponseWriter& writer,
                                   Clock::time_point deadline) { handler(head, body, writer, deadline, peer); }) {}

    AcceptedConnection accepted; // Destroyed last: the S-4 slot outlives the socket.
    const std::string peer;
    ReactorStream stream;
    ConnectionSession session;
    const Responder respond;

    // Written by the thread that serves a request, read by the loop's owner
    // once it has the connection back.
    bool ended = false;

    // The rest belongs to the loop's owner.
    std::uint64_t id = 0;
    State state = State::Running; // Until its first wait for a head.
    bool rejected = false;
    bool registered = false;     // With the loop's epoll descriptor.
    Clock::time_point due{};     // The end of the wait, while in a list.
    Clock::time_point ready_at{}; // When the queued head was complete: S-8 runs from here.
    std::size_t linger_left = 0;
    Connection* previous = nullptr;
    Connection* next = nullptr;
};

// Connections in the order their waits end. All wait equally long, so one
// whose wait begins now goes to the end; the search is for the few whose wait
// began a little earlier, during another thread's request.
class WaitList {
public:
    bool empty() const { return first_ == nullptr; }
    Connection* first() const { return first_; }
    void insert(Connection& connection, Clock::time_point due) {
        auto* before = last_;
        while (before != nullptr && before->due > due) before = before->previous;
        connection.due = due;
        connection.previous = before;
        connection.next = before ? before->next : first_;
        (connection.next ? connection.next->previous : last_) = &connection;
        (before ? before->next : first_) = &connection;
    }
    void remove(Connection& connection) {
        (connection.previous ? connection.previous->next : first_) = connection.next;
        (connection.next ? connection.next->previous : last_) = connection.previous;
        connection.previous = connection.next = nullptr;
    }

private:
    Connection* first_ = nullptr;
    Connection* last_ = nullptr;
};

// The connections of one loop by identifier: a slot number and the count of
// connections the slot has had. An identifier is never used again, so an
// event for a closed connection finds nothing, whoever has its descriptor now.
class ConnectionTable {
public:
    void add(std::unique_ptr<Connection> connection) {
        if (free_.empty()) {
            free_.push_back(static_cast<std::uint32_t>(slots_.size()));
            slots_.emplace_back();
        }
        const auto index = free_.back();
        free_.pop_back();
        auto& slot = slots_[index];
        connection->id = (std::uint64_t{++slot.generation} << 32) | index;
        slot.connection = std::move(connection);
    }
    Connection* find(std::uint64_t id) const {
        const auto index = static_cast<std::uint32_t>(id);
        if (index >= slots_.size() || slots_[index].generation != id >> 32) return nullptr;
        return slots_[index].connection.get();
    }
    void remove(Connection& connection) {
        const auto index = static_cast<std::uint32_t>(connection.id);
        slots_[index].connection.reset();
        free_.push_back(index);
    }

private:
    struct Slot {
        std::uint32_t generation = 0; // From 1 for the first connection: identifier 0 is the loop's own.
        std::unique_ptr<Connection> connection;
    };
    std::vector<Slot> slots_;
    std::vector<std::uint32_t> free_;
};

constexpr std::uint64_t wake_id = 0;

struct Loop {
    Loop() : epoll(::epoll_create1(EPOLL_CLOEXEC), "create an epoll descriptor"),
             wake(::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK), "create an event descriptor") {
        epoll_event event{};
        event.events = EPOLLIN;
        event.data.u64 = wake_id;
        if (::epoll_ctl(epoll.get(), EPOLL_CTL_ADD, wake.get(), &event) != 0) {
            throw std::system_error(errno, std::generic_category(), "watch an event descriptor");
        }
    }

    const Descriptor epoll;
    const Descriptor wake;

    // Who may touch the loop. Even: its owner, which waits, reads heads or
    // keeps the books. Odd: the owner runs a request and touches nothing of
    // the loop. Whoever then adds one (the owner after its request or before
    // a wait, or the monitor) owns the loop from there on; the count only
    // grows, so a thread that comes back late cannot mistake a later turn
    // for its own.
    alignas(64) std::atomic<std::uint64_t> turn{0};
    std::atomic<std::size_t> queued{0}; // ready.size(), for the monitor.
    std::atomic<std::size_t> assigned{0}; // Connections, those being adopted included.

    // From other threads.
    alignas(64) std::mutex inbound_mutex;
    std::vector<std::unique_ptr<Connection>> adopted;
    std::vector<Connection*> returned;
    std::atomic<bool> signalled{false}; // `wake` has been written since the last drain.

    // The owner's.
    ConnectionTable connections;
    WaitList idle;
    WaitList lingering;
    std::deque<Connection*> ready;
    std::vector<std::unique_ptr<Connection>> adopted_now; // drain()'s, kept for their capacity.
    std::vector<Connection*> returned_now;

    void signal() {
        if (signalled.exchange(true, std::memory_order_seq_cst)) return;
        const std::uint64_t one = 1;
        while (::write(wake.get(), &one, sizeof one) < 0 && errno == EINTR) {}
    }
};

} // namespace

class Reactor::Impl {
public:
    Impl(const Options& options, Handler handler)
        : handler_(std::move(handler)), stall_tick_(options.stall_tick),
          kept_spares_(std::max<std::size_t>(16, 2 * options.executors)) {
        const auto count = std::max<std::size_t>(options.executors, 1);
        loops_.reserve(count);
        for (std::size_t i = 0; i < count; ++i) loops_.push_back(std::make_unique<Loop>());
        try {
            for (auto& loop : loops_) {
                if (!reserve_spare()) throw std::system_error(EAGAIN, std::generic_category(), "start an executor");
                give(*loop);
            }
            monitor_ = std::thread([this] { monitor(); });
        } catch (...) {
            stop();
            throw;
        }
    }

    ~Impl() { stop(); }

    void adopt(AcceptedConnection accepted) {
        auto connection = std::make_unique<Connection>(std::move(accepted), handler_, Clock::now());
        if (!socket_io::configure_options(connection->stream.descriptor())) return;
        // The loop with the fewest connections; among equals, in turn.
        const auto start = next_loop_.fetch_add(1, std::memory_order_relaxed);
        Loop* best = nullptr;
        std::size_t least = 0;
        for (std::size_t i = 0; i < loops_.size(); ++i) {
            auto& loop = *loops_[(start + i) % loops_.size()];
            const auto held = loop.assigned.load(std::memory_order_relaxed);
            if (best == nullptr || held < least) {
                best = &loop;
                least = held;
            }
        }
        best->assigned.fetch_add(1, std::memory_order_relaxed);
        {
            std::lock_guard lock(best->inbound_mutex);
            best->adopted.push_back(std::move(connection));
        }
        best->signal();
    }

    Stats stats() const {
        Stats stats;
        for (const auto& loop : loops_) stats.connections += loop->assigned.load(std::memory_order_relaxed);
        stats.handed_over = handed_over_.load(std::memory_order_relaxed);
        stats.taken_over = taken_over_.load(std::memory_order_relaxed);
        std::lock_guard lock(spares_mutex_);
        stats.threads = threads_.size();
        return stats;
    }

private:
    // One request's run on the thread that owned `loop` when it began.
    class Turn final : public platform::BlockingHook {
    public:
        Turn(Impl& reactor, Loop& loop) : reactor_(reactor), loop_(loop), mine_(loop.turn.load(std::memory_order_relaxed) + 1) {
            // Sequentially consistent, with the monitor's store of
            // `monitor_idle_` and its look at the turns: either the monitor
            // sees this turn or this thread sees that it sleeps.
            loop_.turn.store(mine_, std::memory_order_seq_cst);
            if (reactor_.monitor_idle_.load(std::memory_order_seq_cst)) reactor_.wake_monitor();
            platform::blocking_hook = this;
        }
        Turn(const Turn&) = delete;
        Turn& operator=(const Turn&) = delete;
        ~Turn() { platform::blocking_hook = nullptr; }

        void before_blocking() noexcept override {
            if (left_) return;
            switch (reactor_.pass_on(loop_, mine_)) {
            case Pass::Done:
                reactor_.handed_over_.fetch_add(1, std::memory_order_relaxed);
                left_ = true;
                break;
            case Pass::Lost:
                left_ = true;
                break;
            case Pass::NoThread:
                break; // Wait on the loop's time; the monitor tries again.
            }
        }

        // The end of the request: whether this thread still owns the loop.
        bool take_back() {
            if (left_) return false;
            auto expected = mine_;
            return loop_.turn.compare_exchange_strong(expected, mine_ + 1, std::memory_order_acq_rel);
        }

    private:
        Impl& reactor_;
        Loop& loop_;
        const std::uint64_t mine_;
        bool left_ = false;
    };

    // -- The loop, run by its owner ------------------------------------------

    // Runs `loop` until this thread loses it or the reactor stops.
    void own(Loop& loop) {
        std::array<epoll_event, 128> events;
        while (!stopping_.load(std::memory_order_acquire)) {
            const int count = ::epoll_wait(loop.epoll.get(), events.data(), static_cast<int>(events.size()),
                                           wait_time(loop));
            // One reading serves the round: nothing in it waits.
            const auto now = Clock::now();
            for (int i = 0; i < count; ++i) {
                const auto id = events[static_cast<std::size_t>(i)].data.u64;
                if (id == wake_id) {
                    drain(loop, now);
                } else if (auto* connection = loop.connections.find(id)) {
                    readable(loop, *connection, now);
                }
            }
            expire(loop, now); // After the reads: what has arrived is not late because the loop was.
            // Those ready now, each for one request; what they have
            // pipelined goes behind the requests of the next look at epoll.
            for (auto left = loop.ready.size(); left != 0; --left) {
                auto& connection = *loop.ready.front();
                loop.ready.pop_front();
                loop.queued.store(loop.ready.size(), std::memory_order_relaxed);
                connection.state = Connection::State::Running;
                if (!run(loop, connection)) return;
                settle(loop, connection);
            }
        }
    }

    int wait_time(const Loop& loop) const {
        if (!loop.ready.empty()) return 0;
        auto due = Clock::time_point::max();
        if (!loop.idle.empty()) due = loop.idle.first()->due;
        if (!loop.lingering.empty()) due = std::min(due, loop.lingering.first()->due);
        if (due == Clock::time_point::max()) return -1;
        const auto left = std::chrono::ceil<std::chrono::milliseconds>(due - Clock::now()).count();
        return static_cast<int>(std::clamp<std::int64_t>(left, 0, 60'000));
    }

    void expire(Loop& loop, Clock::time_point now) {
        while (!loop.idle.empty() && loop.idle.first()->due <= now) {
            auto& connection = *loop.idle.first();
            loop.idle.remove(connection);
            close(loop, connection); // HeadTimeout: no answer.
        }
        while (!loop.lingering.empty() && loop.lingering.first()->due <= now) {
            auto& connection = *loop.lingering.first();
            loop.lingering.remove(connection);
            close(loop, connection);
        }
    }

    void drain(Loop& loop, Clock::time_point now) {
        std::uint64_t count = 0;
        (void)!::read(loop.wake.get(), &count, sizeof count);
        // Cleared first: what is added after the swap below signals again.
        loop.signalled.store(false, std::memory_order_seq_cst);
        {
            std::lock_guard lock(loop.inbound_mutex);
            loop.adopted_now.swap(loop.adopted);
            loop.returned_now.swap(loop.returned);
        }
        for (auto& adopted : loop.adopted_now) {
            auto& connection = *adopted;
            loop.connections.add(std::move(adopted));
            await_head(loop, connection);
        }
        loop.adopted_now.clear();
        for (auto* connection : loop.returned_now) settle(loop, *connection, now);
        loop.returned_now.clear();
    }

    void readable(Loop& loop, Connection& connection, Clock::time_point now) {
        switch (connection.state) {
        case Connection::State::Queued:
            return;
        case Connection::State::Running:
            // Another thread serves it, or this event would not be seen
            // here. Its input stays in the socket; without this, epoll would
            // report it over and over. settle() watches it again.
            unwatch(loop, connection);
            return;
        case Connection::State::Idle: {
            const auto space = connection.session.input_space();
            const auto count = tcp_io::receive(connection.stream.descriptor(), space);
            if (count > 0) {
                connection.session.received(static_cast<std::size_t>(count));
                next_head(loop, connection, now);
                return;
            }
            if (count < 0 && (tcp_io::interrupted() || tcp_io::would_block())) return;
            loop.idle.remove(connection); // Closed by the client, between requests or within a head.
            close(loop, connection);
            return;
        }
        case Connection::State::Lingering: {
            std::array<char, 4096> discarded;
            const auto count = tcp_io::receive(
                connection.stream.descriptor(),
                std::span(discarded).first(std::min(connection.linger_left, discarded.size())));
            if (count < 0 && (tcp_io::interrupted() || tcp_io::would_block())) return;
            if (count > 0) connection.linger_left -= static_cast<std::size_t>(count);
            if (count <= 0 || connection.linger_left == 0) {
                loop.lingering.remove(connection);
                close(loop, connection);
            }
            return;
        }
        }
    }

    // Decodes what the connection has received and queues it when that
    // completes a head, whose S-8 deadline then runs from `now`.
    void next_head(Loop& loop, Connection& connection, Clock::time_point now) {
        const auto step = connection.session.advance_head();
        if (step == ConnectionSession::HeadStep::NeedInput) {
            // One that was idle already keeps its place: the wait for a head
            // ends at the same time however its bytes trickle in.
            if (connection.state != Connection::State::Idle) await_head(loop, connection);
            return;
        }
        if (connection.state == Connection::State::Idle) loop.idle.remove(connection);
        if (step == ConnectionSession::HeadStep::Failed) {
            close(loop, connection);
            return;
        }
        connection.rejected = step == ConnectionSession::HeadStep::Rejected;
        connection.ready_at = now;
        connection.state = Connection::State::Queued;
        loop.ready.push_back(&connection);
        loop.queued.store(loop.ready.size(), std::memory_order_relaxed);
    }

    // The connection is in no list.
    void await_head(Loop& loop, Connection& connection) {
        if (!watch(loop, connection)) {
            close(loop, connection);
            return;
        }
        connection.state = Connection::State::Idle;
        loop.idle.insert(connection, connection.session.head_deadline());
    }

    // Serves the queued head of `connection`. False when this thread no longer
    // owns the loop: the connection has then been returned to it.
    bool run(Loop& loop, Connection& connection) {
        Turn turn(*this, loop);
        std::optional<ConnectionEnd> end;
        try {
            end = connection.rejected
                ? connection.session.reject(connection.stream)
                : connection.session.serve_request(connection.stream, connection.respond, connection.ready_at);
        } catch (...) {
            end = ConnectionEnd::StreamFailure;
        }
        connection.ended = end.has_value();
        if (turn.take_back()) return true;
        {
            std::lock_guard lock(loop.inbound_mutex);
            loop.returned.push_back(&connection);
        }
        loop.signal();
        return false;
    }

    // After a request: the next head, the wait before the close, or the close.
    void settle(Loop& loop, Connection& connection) {
        if (!connection.ended) {
            next_head(loop, connection, connection.session.head_started());
        } else {
            settle(loop, connection, Clock::now());
        }
    }

    void settle(Loop& loop, Connection& connection, Clock::time_point now) {
        if (!connection.ended) {
            next_head(loop, connection, connection.session.head_started());
        } else if (connection.stream.lingering() && watch(loop, connection)) {
            connection.state = Connection::State::Lingering;
            connection.linger_left = TcpStream::linger_bytes;
            loop.lingering.insert(connection, now + TcpStream::linger_time);
        } else {
            close(loop, connection);
        }
    }

    bool watch(Loop& loop, Connection& connection) {
        if (connection.registered) return true;
        epoll_event event{};
        event.events = EPOLLIN;
        event.data.u64 = connection.id;
        connection.registered =
            ::epoll_ctl(loop.epoll.get(), EPOLL_CTL_ADD, connection.stream.descriptor(), &event) == 0;
        return connection.registered;
    }

    void unwatch(Loop& loop, Connection& connection) {
        if (!connection.registered) return;
        epoll_event event{};
        (void)::epoll_ctl(loop.epoll.get(), EPOLL_CTL_DEL, connection.stream.descriptor(), &event);
        connection.registered = false;
    }

    // The connection is in no list. Unwatched explicitly: a process being
    // started can hold a copy of the socket until its exec, and epoll would
    // go on reporting that.
    void close(Loop& loop, Connection& connection) {
        unwatch(loop, connection);
        loop.connections.remove(connection);
        loop.assigned.fetch_sub(1, std::memory_order_relaxed);
    }

    // -- Threads -------------------------------------------------------------

    enum class Pass { Done, Lost, NoThread };

    // Gives `loop` to a spare thread if it is still in the turn `mine`.
    Pass pass_on(Loop& loop, std::uint64_t mine) noexcept {
        // The thread first: a loop must never be left without an owner.
        if (!reserve_spare()) return Pass::NoThread;
        if (!loop.turn.compare_exchange_strong(mine, mine + 1, std::memory_order_acq_rel)) {
            std::lock_guard lock(spares_mutex_);
            --reserved_;
            return Pass::Lost;
        }
        give(loop);
        return Pass::Done;
    }

    void give(Loop& loop) noexcept {
        {
            std::lock_guard lock(spares_mutex_);
            vacant_.push_back(&loop);
        }
        spare_wanted_.notify_one();
    }

    // Sets a spare thread aside for the next give(), starting one if needed.
    bool reserve_spare() noexcept {
        std::list<std::thread> finished;
        bool reserved = true;
        {
            std::lock_guard lock(spares_mutex_);
            finished.swap(finished_);
            if (parked_ <= reserved_) {
                try {
                    threads_.emplace_front();
                    const auto self = threads_.begin();
                    try {
                        *self = std::thread([this, self] { spare(self); });
                        (void)::pthread_setname_np(self->native_handle(), "neura-executor");
                        ++parked_; // On its way to the wait in spare().
                    } catch (...) {
                        threads_.erase(self);
                        reserved = false;
                    }
                } catch (...) {
                    reserved = false;
                }
            }
            if (reserved) ++reserved_;
        }
        for (auto& thread : finished) thread.join();
        return reserved;
    }

    // An executor's thread: owns the loops it is given, one after another.
    // parked_ >= reserved_ >= vacant_.size() holds whenever the lock is free.
    void spare(std::list<std::thread>::iterator self) {
        std::unique_lock lock(spares_mutex_);
        for (;;) {
            spare_wanted_.wait(lock, [this] { return !vacant_.empty() || stopping_.load(std::memory_order_relaxed); });
            --parked_;
            if (vacant_.empty()) break;
            auto& loop = *vacant_.front();
            vacant_.pop_front();
            --reserved_;
            lock.unlock();
            own(loop);
            lock.lock();
            if (stopping_.load(std::memory_order_relaxed) || parked_ - reserved_ >= kept_spares_) break;
            ++parked_;
        }
        finished_.splice(finished_.begin(), threads_, self);
        if (threads_.empty()) all_finished_.notify_all();
    }

    // -- The monitor ---------------------------------------------------------

    void wake_monitor() {
        if (!monitor_idle_.exchange(false, std::memory_order_seq_cst)) return;
        { std::lock_guard lock(monitor_mutex_); } // The monitor is in its wait, or has not checked yet.
        monitor_wake_.notify_one();
    }

    bool any_running() const {
        return std::ranges::any_of(loops_, [](const auto& loop) { return loop->turn.load(std::memory_order_seq_cst) & 1; });
    }

    // Whether the loop has work besides the request that holds it.
    static bool has_work(const Loop& loop) {
        if (loop.queued.load(std::memory_order_relaxed) != 0) return true;
        pollfd entry{loop.epoll.get(), POLLIN, 0};
        return ::poll(&entry, 1, 0) > 0;
    }

    void monitor() {
        constexpr int quiet_ticks = 100;  // Without a request, before the monitor sleeps.
        constexpr int longest_hold = 100; // Ticks one request may hold a loop that seems idle: its timers wait.
        struct Seen {
            std::uint64_t turn = 0;
            int ticks = 0;
        };
        std::vector<Seen> seen(loops_.size());
        int quiet = 0;
        std::unique_lock lock(monitor_mutex_);
        while (!stopping_.load(std::memory_order_acquire)) {
            if (quiet >= quiet_ticks) {
                monitor_idle_.store(true, std::memory_order_seq_cst);
                if (!any_running()) {
                    monitor_wake_.wait(lock, [this] {
                        return !monitor_idle_.load(std::memory_order_seq_cst) || stopping_.load(std::memory_order_acquire);
                    });
                }
                monitor_idle_.store(false, std::memory_order_seq_cst);
                quiet = 0;
            }
            monitor_wake_.wait_for(lock, stall_tick_);
            ++quiet;
            for (std::size_t i = 0; i < loops_.size(); ++i) {
                auto& loop = *loops_[i];
                const auto turn = loop.turn.load(std::memory_order_acquire);
                if (turn != seen[i].turn) {
                    seen[i] = {turn, 0};
                    quiet = 0;
                    continue;
                }
                if ((turn & 1) == 0) continue;
                quiet = 0;
                if (++seen[i].ticks < longest_hold && !has_work(loop)) continue;
                if (pass_on(loop, turn) == Pass::Done) taken_over_.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }

    void stop() {
        {
            std::scoped_lock lock(spares_mutex_, monitor_mutex_);
            stopping_.store(true, std::memory_order_release);
        }
        monitor_wake_.notify_all();
        if (monitor_.joinable()) monitor_.join();
        spare_wanted_.notify_all();
        for (auto& loop : loops_) loop->signal();
        std::unique_lock lock(spares_mutex_);
        all_finished_.wait(lock, [this] { return threads_.empty(); });
        lock.unlock();
        for (auto& thread : finished_) thread.join();
        finished_.clear();
    }

    const Handler handler_;
    const std::chrono::microseconds stall_tick_;
    const std::size_t kept_spares_;
    std::vector<std::unique_ptr<Loop>> loops_;
    std::atomic<std::size_t> next_loop_{0};
    std::atomic<bool> stopping_{false};
    std::atomic<std::uint64_t> handed_over_{0};
    std::atomic<std::uint64_t> taken_over_{0};

    mutable std::mutex spares_mutex_;
    std::condition_variable spare_wanted_;
    std::condition_variable all_finished_;
    std::deque<Loop*> vacant_;           // Loops given away and not yet taken.
    std::size_t parked_ = 0;             // Threads waiting for a loop, those just started included.
    std::size_t reserved_ = 0;           // Of them, set aside for a loop.
    std::list<std::thread> threads_;     // Running; each moves itself to finished_ as its last act.
    std::list<std::thread> finished_;

    std::mutex monitor_mutex_;
    std::condition_variable monitor_wake_;
    std::atomic<bool> monitor_idle_{false};
    std::thread monitor_;
};

Reactor::Reactor(const Options& options, Handler handler) : impl_(std::make_unique<Impl>(options, std::move(handler))) {}
Reactor::~Reactor() = default;
void Reactor::adopt(AcceptedConnection connection) { impl_->adopt(std::move(connection)); }
Reactor::Stats Reactor::stats() const { return impl_->stats(); }

} // namespace neura::server::http

#endif // __linux__
