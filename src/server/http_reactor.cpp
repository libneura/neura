#ifdef __linux__

#include "server/http_reactor.hpp"
#include "server/http_tcp_stream.hpp"
#include "server/request_stack.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cerrno>
#include <condition_variable>
#include <deque>
#include <exception>
#include <iterator>
#include <list>
#include <map>
#include <mutex>
#include <new>
#include <optional>
#include <set>
#include <span>
#include <pthread.h>
#include <span>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <system_error>
#include <thread>
#include <unordered_map>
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

struct Client;
struct Connection;
struct Exchange;
struct Loop;

// What a run asks of the reactor.
class LoopGiver {
public:
    // Gives `loop` to another thread if it is still in the turn `mine`; false
    // when there is none, and the loop has to wait with its request.
    virtual bool give_before_wait(Loop& loop, std::uint64_t mine) noexcept = 0;

protected:
    ~LoopGiver() = default;
};

// The request that a connection runs, as its waits see it. The request's side
// calls the BlockingHook; the rest is for the thread that runs it (`turn`,
// `left`) and for the loop's owner while it is suspended.
class Run final : public platform::BlockingHook {
public:
    enum class Wait : std::uint8_t { None, Descriptor, Several, Unpark };

    explicit Run(Exchange& exchange) : exchange_(exchange) {}

    void before_blocking() noexcept override {
        stays_ = true;
        if (!left) left = giver->give_before_wait(*loop, turn);
    }
    platform::Waited wait_descriptor(int number, short wanted, Clock::time_point until) noexcept override {
        if (stack == nullptr || stays_) return platform::Waited::NotHere;
        single = {number, wanted, false};
        descriptors = {&single, 1};
        return suspend(Wait::Descriptor, until);
    }
    platform::Waited wait_descriptors(std::span<const platform::DescriptorWait> waits,
                                      Clock::time_point until) noexcept override {
        if (stack == nullptr || stays_) return platform::Waited::NotHere;
        descriptors = waits; // On the request's stack, which keeps them.
        return suspend(Wait::Several, until);
    }
    bool prepare_park() noexcept override {
        if (stack == nullptr || stays_) return false;
        state_.store(Unparked::No, std::memory_order_relaxed); // What follows it is ordered by the caller's mutex.
        return true;
    }
    platform::Waited park(Clock::time_point until) noexcept override { return suspend(Wait::Unpark, until); }
    void unpark() noexcept override;

    // For the loop's owner. From await_unpark() on, unpark() hands the
    // connection to the loop; false when it has come already.
    bool await_unpark() {
        auto expected = Unparked::No;
        return state_.compare_exchange_strong(expected, Unparked::Awaited, std::memory_order_acq_rel);
    }
    // Ends that; false when the connection is on its way to the loop.
    bool stop_awaiting() {
        auto expected = Unparked::Awaited;
        return state_.compare_exchange_strong(expected, Unparked::No, std::memory_order_acq_rel);
    }

    // Set for a request.
    void begin(LoopGiver& reactor, Loop& home) {
        giver = &reactor;
        loop = &home;
        wait = Wait::None;
        stays_ = false;
    }

    LoopGiver* giver = nullptr;
    Loop* loop = nullptr;
    std::unique_ptr<RequestStack> stack; // Null: the request runs on the thread's.
    // Of the thread that runs it.
    std::uint64_t turn = 0;
    bool left = false; // The loop has been given away.
    // What a suspended request waits for, and how that ended.
    Wait wait = Wait::None;
    platform::DescriptorWait single;
    std::span<const platform::DescriptorWait> descriptors; // Of a wait for descriptors.
    Clock::time_point until{};
    platform::Waited ended = platform::Waited::NotHere;
    bool listed = false; // In the loop's `suspended` or `parked`, by `wait`.

private:
    enum class Unparked : std::uint8_t { No, Awaited, Yes };

    platform::Waited suspend(Wait kind, Clock::time_point time) noexcept {
        wait = kind;
        until = time;
        stack->suspend();
        wait = Wait::None;
        return ended;
    }

    Exchange& exchange_;
    std::atomic<Unparked> state_{Unparked::No};
    bool stays_ = false; // On its thread, to its end.
};

// What a connection needs from the first byte of a head to the end of its
// response, and the bulk of its memory. A connection borrows one of its loop's
// (ExchangePool) when bytes come, and gives it back once it has been idle for
// a while: a busy one keeps it from request to request.
struct Exchange {
    Exchange(const Reactor::Handler& handler, const ConnectionLimits& limits, Clock::time_point now);

    Connection* connection = nullptr;
    const Responder respond;
    Run run{*this};
    ConnectionSession session; // Last: it ends with its input buffer, of which most requests touch little.
};

// The memory of a reactor's exchanges, mapped in blocks. Not from malloc: a
// loop changes its thread, so the exchanges of each burst would come from
// another of its arenas, and an arena keeps what it has. Here what is given
// back returns to the system at once.
class ExchangeStore {
public:
    ExchangeStore() = default;
    ExchangeStore(const ExchangeStore&) = delete;
    ExchangeStore& operator=(const ExchangeStore&) = delete;
    ~ExchangeStore() {
        for (const auto& [start, block] : blocks_) (void)::munmap(start, block_size);
    }

    struct Delete {
        ExchangeStore* store = nullptr;
        void operator()(Exchange* exchange) const noexcept { store->free({&exchange, 1}); }
    };
    using Pointer = std::unique_ptr<Exchange, Delete>;

    template <typename... Arguments>
    Pointer make(Arguments&&... arguments) {
        void* slot = take();
        try {
            return Pointer(::new (slot) Exchange(std::forward<Arguments>(arguments)...), Delete{this});
        } catch (...) {
            std::lock_guard lock(mutex_);
            give_back({&slot, 1});
            throw;
        }
    }

    // Together, neighbours cost one system call. Meanwhile other threads can
    // wait for the process's address space: hence only a few at once.
    void free(std::span<Exchange* const> exchanges) noexcept {
        std::array<void*, at_once> slots;
        while (!exchanges.empty()) {
            const auto count = std::min(exchanges.size(), slots.size());
            for (std::size_t i = 0; i < count; ++i) {
                exchanges[i]->~Exchange();
                slots[i] = exchanges[i];
            }
            std::lock_guard lock(mutex_);
            give_back(std::span(slots).first(count));
            exchanges = exchanges.subspan(count);
        }
    }

    static constexpr std::size_t at_once = 16;

private:
    static constexpr std::size_t slots_per_block = 64;
    // Whole pages for each, so that one can be given back alone.
    static std::size_t page() {
        static const auto size = static_cast<std::size_t>(::sysconf(_SC_PAGESIZE));
        return size;
    }
    const std::size_t slot_size = (sizeof(Exchange) + page() - 1) / page() * page();
    const std::size_t block_size = slot_size * slots_per_block;

    void* take() {
        std::lock_guard lock(mutex_);
        if (with_space_.empty()) {
            void* start = ::mmap(nullptr, block_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (start == MAP_FAILED) throw std::bad_alloc();
            // A huge page would hold the unused parts of the buffers.
            (void)::madvise(start, block_size, MADV_NOHUGEPAGE);
            try {
                blocks_.try_emplace(static_cast<char*>(start));
                with_space_.insert(static_cast<char*>(start));
            } catch (...) {
                blocks_.erase(static_cast<char*>(start));
                (void)::munmap(start, block_size);
                throw;
            }
        }
        // The lowest first, so that the others empty.
        char* const start = *with_space_.begin();
        auto& block = blocks_.find(start)->second;
        const auto index = static_cast<std::size_t>(std::countr_one(block.used));
        block.used |= std::uint64_t{1} << index;
        if (~block.used == 0) block.full = with_space_.extract(with_space_.begin());
        return start + index * slot_size;
    }

    // Reorders `slots`. Holds the mutex.
    void give_back(std::span<void*> slots) noexcept {
        std::ranges::sort(slots, std::less<>());
        while (!slots.empty()) {
            const auto at = std::prev(blocks_.upper_bound(static_cast<char*>(slots.front())));
            char* const start = at->first;
            auto& block = at->second;
            std::uint64_t freed = 0;
            while (!slots.empty() && static_cast<char*>(slots.front()) < start + block_size) {
                freed |= std::uint64_t{1} << (static_cast<std::size_t>(static_cast<char*>(slots.front()) - start) / slot_size);
                slots = slots.subspan(1);
            }
            block.used &= ~freed;
            if (!block.full.empty()) with_space_.insert(std::move(block.full)); // Allocates nothing.
            // Unmapping can fail where it would split a mapping; the block then stays, without its pages.
            if (block.used == 0 && ::munmap(start, block_size) == 0) {
                with_space_.erase(start);
                blocks_.erase(at);
                continue;
            }
            while (freed != 0) {
                const auto first = static_cast<std::size_t>(std::countr_zero(freed));
                const auto count = static_cast<std::size_t>(std::countr_one(freed >> first));
                (void)::madvise(start + first * slot_size, count * slot_size, MADV_DONTNEED);
                freed &= count == slots_per_block ? 0 : ~(((std::uint64_t{1} << count) - 1) << first);
            }
        }
    }

    std::mutex mutex_;
    struct Block {
        std::uint64_t used = 0; // A bit for each slot.
        std::set<char*>::node_type full; // Its entry of with_space_, while it has none to give.
    };
    std::map<char*, Block> blocks_; // By start.
    std::set<char*> with_space_;    // The starts of those with a free slot.
};

struct Connection final : Admission::Waiter {
    enum class State {
        Idle,      // Waiting for (the rest of) a head: in `idle`, until the head's deadline. Without an exchange
                   // after a while without a byte of it, like one that lingers; all others have one.
        Waiting,   // For an S-1 slot: in `waiting`, until its host's time for that ends.
        Queued,    // A request can run or be refused: in `ready`.
        Running,   // A thread serves it. The loop touches nothing but `registered`.
        Suspended, // Its request waits without a thread: in `suspended`, until that wait's end.
        Resumable, // That wait is over: in `resumable`.
        Lingering, // Its last response is written: in `lingering`, reads are discarded.
    };

    Connection(AcceptedConnection from, Clock::time_point now)
        : accepted(std::move(from)), peer(accepted.peer()), stream(accepted.release_socket()),
          due(now + accepted.limits().head_timeout) {}

    void decided(Admission::Verdict given) noexcept override;

    AcceptedConnection accepted; // Destroyed last: the S-4 slot outlives the socket.
    const std::string& peer; // Of `accepted`.
    ReactorStream stream;
    ExchangeStore::Pointer exchange; // Attached and detached by the loop's owner.

    // Written by the thread that serves a request, read by the loop's owner
    // once it has the connection back.
    bool ended = false;
    bool received = false; // Counted by Admission::received(), and not yet the handler's.
    // Written by decided() while the connection waits; read once it is over.
    Admission::Verdict verdict = Admission::Verdict::Handler;

    // The rest belongs to the loop's owner.
    std::uint64_t id = 0;
    Loop* loop = nullptr;
    Client* client = nullptr;
    State state = State::Running; // Until its first wait for a head.
    bool rejected = false;
    bool body_missing = false;   // While queued: no byte of the request's body has been received.
    bool registered = false;     // With the loop's epoll descriptor.
    Clock::time_point due;       // The end of the wait, while in a list; until the first, that of the wait for a head.
    Clock::time_point ready_at{}; // When the queued head was complete: S-8 runs from here.
    std::size_t linger_left = 0;
    std::size_t lent_at = 0; // With an exchange: its place in the pool's `lent_`.
    Connection* previous = nullptr; // In the one list it is in.
    Connection* next = nullptr;
};

Exchange::Exchange(const Reactor::Handler& handler, const ConnectionLimits& limits, Clock::time_point now)
    : respond([this, &handler](const RequestHead& head, RequestBody& body, ResponseWriter& writer,
                               Clock::time_point deadline) {
          auto& served = *connection;
          served.received = false;
          handler(head, body, writer, deadline, served.peer,
                  std::exchange(served.verdict, Admission::Verdict::Handler));
      }),
      session(limits, now) {}

// The exchanges of one loop: those lent to its connections, and the spare
// ones, the warmest last. Of these a few stay, and the others are freed once
// none has been needed for a while.
class ExchangePool {
public:
    explicit ExchangePool(ExchangeStore& store) : store_(store) {}
    ~ExchangePool() {
        while (!spare_.empty()) free_first(std::min(spare_.size(), ExchangeStore::at_once));
    }

    // For `connection`, whose next head's deadline is `due`: nothing of the
    // exchange's earlier connections is left to read in it.
    void attach(Connection& connection, const Reactor::Handler& handler) {
        const auto& limits = connection.accepted.limits();
        const auto started = connection.due - limits.head_timeout;
        if (spare_.empty()) {
            auto made = store_.make(handler, limits, started);
            add(connection);
            connection.exchange = std::move(made);
            count(1);
        } else {
            add(connection);
            connection.exchange = std::move(spare_.back());
            spare_.pop_back();
            least_ = std::min(least_, spare_.size());
            connection.exchange->session.restart(limits, started);
        }
        connection.exchange->connection = &connection;
    }
    void detach(Connection& connection) {
        if (connection.exchange == nullptr) return;
        leave(connection);
        connection.exchange->connection = nullptr;
        spare_.push_back(std::move(connection.exchange));
    }

    // For a connection that comes from another loop, or goes to one, with its exchange.
    void add(Connection& connection) {
        idle_ = true; // Until trim() has looked.
        connection.lent_at = lent_.size();
        lent_.push_back(&connection);
    }
    void leave(Connection& connection) noexcept {
        lent_.back()->lent_at = connection.lent_at;
        lent_[connection.lent_at] = lent_.back();
        lent_.pop_back();
    }

    // A connection with an exchange waits for a head again.
    void idles() { idle_ = true; }

    // Made here less freed here; an exchange can move to another loop with its
    // connection, so only the sum over the loops means something.
    std::ptrdiff_t made() const { return made_.load(std::memory_order_relaxed); }

    // When trim() has something to do, or never.
    Clock::time_point due() const {
        return idle_ || unseen_ != 0 || spare_.size() > kept ? trim_at_ : Clock::time_point::max();
    }
    // At each look, takes back what idle connections have, and frees what has
    // been spare since the last. A few at a time, with pauses: other requests
    // wait for each part, those of other loops too where they need the
    // address space.
    void trim(Clock::time_point now) {
        if (now >= trim_at_) trim_now(now);
    }

private:
    static constexpr std::size_t kept = 16;
    static constexpr std::chrono::milliseconds interval{100};
    static constexpr std::chrono::milliseconds pause{1};
    static constexpr std::size_t looked_at_once = 256;

    // Seldom, so not a part of the loop, which would call other things instead.
    [[gnu::noinline]] void trim_now(Clock::time_point now) {
        if (excess_ == 0 && unseen_ == 0) {
            // Those at the front have lain there since the last look.
            excess_ = spare_.size() > kept ? std::min(least_, spare_.size() - kept) : 0;
            least_ = spare_.size();
            unseen_ = lent_.size();
            idle_ = false;
        }
        // From the back: detach() fills a gap with the last, which has been seen.
        unseen_ = std::min(unseen_, lent_.size());
        for (auto left = std::min(unseen_, looked_at_once); left != 0; --left) {
            auto& connection = *lent_[--unseen_];
            if (connection.state != Connection::State::Idle || !connection.exchange->session.untouched()) continue;
            if (connection.due - connection.accepted.limits().head_timeout + interval <= now) {
                detach(connection);
            } else {
                idle_ = true; // For the next look.
            }
        }
        // Some of them may have been lent since the look.
        excess_ = std::min({excess_, least_, spare_.size() > kept ? spare_.size() - kept : 0});
        const auto part = std::min(excess_, ExchangeStore::at_once);
        if (part != 0) {
            free_first(part);
            count(-static_cast<std::ptrdiff_t>(part));
            excess_ -= part;
            least_ = std::min(least_, spare_.size());
        }
        trim_at_ = now + (excess_ != 0 || unseen_ != 0 ? pause : interval);
    }

    void count(std::ptrdiff_t change) { made_.store(made() + change, std::memory_order_relaxed); }

    void free_first(std::size_t number) noexcept {
        std::array<Exchange*, ExchangeStore::at_once> exchanges;
        for (std::size_t i = 0; i < number; ++i) exchanges[i] = spare_[i].release();
        spare_.erase(spare_.begin(), spare_.begin() + static_cast<std::ptrdiff_t>(number));
        store_.free(std::span(exchanges).first(number));
    }

    ExchangeStore& store_;
    std::vector<Connection*> lent_; // To these.
    std::size_t unseen_ = 0;        // Of them, the first so many: still to be looked at.
    bool idle_ = false;             // Whether one of them may be idle, and so give its exchange back.
    std::vector<ExchangeStore::Pointer> spare_;
    std::size_t least_ = 0;  // Of them, since trim() last looked.
    std::size_t excess_ = 0; // Of them, still to be freed.
    Clock::time_point trim_at_{};
    std::atomic<std::ptrdiff_t> made_{0}; // Written by the loop's owner.
};

// The loop's connections from one address, and those of them that are queued.
struct Client {
    std::size_t connections = 0;
    Connection* first = nullptr;
    Connection* last = nullptr;
    Client* previous = nullptr; // Among the clients with queued connections.
    Client* next = nullptr;
};

template <typename Node>
void link_back(Node& node, Node*& first, Node*& last) {
    node.previous = last;
    node.next = nullptr;
    (last ? last->next : first) = &node;
    last = &node;
}
template <typename Node>
void link_front(Node& node, Node*& first, Node*& last) {
    node.previous = nullptr;
    node.next = first;
    (first ? first->previous : last) = &node;
    first = &node;
}
template <typename Node>
void unlink(Node& node, Node*& first, Node*& last) {
    (node.previous ? node.previous->next : first) = node.next;
    (node.next ? node.next->previous : last) = node.previous;
    node.previous = node.next = nullptr;
}

// The connections to serve: the clients in turn, one connection each.
class ReadyQueue {
public:
    std::size_t size() const { return size_; }
    bool empty() const { return size_ == 0; }
    void push(Connection& connection, bool before_its_clients_others = false) {
        auto& client = *connection.client;
        if (client.first == nullptr) link_back(client, first_, last_);
        if (before_its_clients_others) {
            link_front(connection, client.first, client.last);
        } else {
            link_back(connection, client.first, client.last);
        }
        ++size_;
    }
    Connection& pop() {
        auto& client = *first_;
        auto& connection = *client.first;
        remove(connection);
        if (client.first != nullptr && client.next != nullptr) {
            unlink(client, first_, last_);
            link_back(client, first_, last_);
        }
        return connection;
    }
    // One whose turn is far off.
    Connection& pop_last() {
        auto& connection = *last_->last;
        remove(connection);
        return connection;
    }

private:
    void remove(Connection& connection) {
        auto& client = *connection.client;
        unlink(connection, client.first, client.last);
        if (client.first == nullptr) unlink(client, first_, last_);
        --size_;
    }

    Client* first_ = nullptr;
    Client* last_ = nullptr;
    std::size_t size_ = 0;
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
    void remove(Connection& connection) { unlink(connection, first_, last_); }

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
    std::unique_ptr<Connection> remove(Connection& connection) {
        const auto index = static_cast<std::uint32_t>(connection.id);
        free_.push_back(index);
        return std::move(slots_[index].connection);
    }
    template <typename Visit>
    void each(Visit visit) {
        for (auto& slot : slots_) if (slot.connection) visit(*slot.connection);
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
// In an identifier: the event is for what the connection's request waits
// for, not for its socket. No table has so many slots.
constexpr std::uint64_t request_bit = std::uint64_t{1} << 31;
constexpr std::uint64_t several_bit = std::uint64_t{1} << 30; // With it: of a wait for several descriptors.

struct Loop {
    explicit Loop(ExchangeStore& store)
        : epoll(::epoll_create1(EPOLL_CLOEXEC), "create an epoll descriptor"),
          wake(::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK), "create an event descriptor"), exchanges(store) {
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
    std::atomic<std::size_t> queued{0}; // Requests to run or go on with, for the monitor.
    std::atomic<std::size_t> asleep{0}; // Requests in `suspended`, likewise.
    std::atomic<std::size_t> assigned{0}; // Connections, those being adopted included.
    std::atomic<std::uint64_t> suspensions{0};

    // From other threads.
    alignas(64) std::mutex inbound_mutex;
    std::vector<std::unique_ptr<Connection>> adopted;
    std::vector<Connection*> returned;
    std::vector<Connection*> decided; // Their wait for a slot is over.
    std::vector<Connection*> unparked; // The wait of their request is over.
    std::atomic<bool> nudged{false};   // Set instead of a signal by a request that runs on this loop's time.
    std::atomic<bool> signalled{false}; // `wake` has been written since the last drain.
    std::atomic<bool> sleeping{false};  // The owner has nothing to do. Cleared by whoever gives it work.

    // The owner's.
    std::unordered_map<std::string, Client> clients;
    ConnectionTable connections;
    ExchangePool exchanges;
    WaitList idle;
    WaitList waiting;
    WaitList lingering;
    // Requests that have suspended themselves for a descriptor, and for
    // another request. The waits of a list end at about the same distance,
    // and those for a pool's connection at a far greater one than the others.
    WaitList suspended;
    WaitList parked;
    ReadyQueue ready;
    Connection* resumable_first = nullptr;
    Connection* resumable_last = nullptr;
    std::size_t resumable = 0;
    std::size_t begun = 0; // Requests that have begun and not yet been settled, in any thread.
    std::vector<std::unique_ptr<RequestStack>> stacks; // Not in use; the last is the warmest.
    std::vector<std::unique_ptr<Connection>> adopted_now; // drain()'s and give_away()'s, kept for their capacity.
    std::vector<Connection*> returned_now;
    std::vector<Connection*> decided_now;
    std::vector<Connection*> unparked_now;
    // How busy it is, for balance().
    Clock::time_point last_end{};     // Of a request.
    Clock::time_point busy_since{};   // Requests have followed one another without a gap.
    std::uint64_t busy_with = 0;      // The connection of the first of them,
    bool busy_with_others = false;    // and whether there were others.
    std::chrono::nanoseconds cost{0}; // Of one request, averaged over the latest.

    void signal() {
        if (signalled.exchange(true, std::memory_order_seq_cst)) return;
        const std::uint64_t one = 1;
        while (::write(wake.get(), &one, sizeof one) < 0 && errno == EINTR) {}
    }
};

void Connection::decided(Admission::Verdict given) noexcept {
    verdict = given;
    auto& home = *loop;
    {
        std::lock_guard lock(home.inbound_mutex);
        home.decided.push_back(this);
    }
    // The loop may have served, moved or closed the connection by now.
    home.signal();
}

void Run::unpark() noexcept {
    if (state_.exchange(Unparked::Yes, std::memory_order_acq_rel) != Unparked::Awaited) return;
    auto& home = *loop;
    {
        std::lock_guard lock(home.inbound_mutex);
        home.unparked.push_back(exchange_.connection);
    }
    // The connection's request may have ended by now.
    if (const auto* here = static_cast<const Run*>(platform::current_blocking_hook());
        here != nullptr && here->loop == &home && !here->left) {
        // This thread looks when its request ends or waits. If the loop has
        // been taken from it, its new owner may have looked already.
        home.nudged.store(true, std::memory_order_seq_cst);
        if (home.turn.load(std::memory_order_seq_cst) == here->turn) return;
    }
    home.signal();
}

} // namespace

class Reactor::Impl final : LoopGiver {
public:
    Impl(const Options& options, Handler handler)
        : handler_(std::move(handler)), admission_(options.admission), stall_tick_(options.stall_tick),
          request_stacks_(options.request_stacks && RequestStack::supported()),
          kept_spares_(std::max<std::size_t>(16, 2 * options.executors)) {
        const auto count = std::max<std::size_t>(options.executors, 1);
        loops_.reserve(count);
        for (std::size_t i = 0; i < count; ++i) loops_.push_back(std::make_unique<Loop>(exchanges_));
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
        auto connection = std::make_unique<Connection>(std::move(accepted), Clock::now());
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
        stats.moved = moved_.load(std::memory_order_relaxed);
        std::ptrdiff_t exchanges = 0;
        for (const auto& loop : loops_) exchanges += loop->exchanges.made();
        stats.exchanges = static_cast<std::size_t>(std::max<std::ptrdiff_t>(exchanges, 0)); // One may be on its way.
        for (const auto& loop : loops_) stats.suspended += loop->suspensions.load(std::memory_order_relaxed);
        std::lock_guard lock(spares_mutex_);
        stats.threads = threads_.size();
        return stats;
    }

private:
    bool give_before_wait(Loop& loop, std::uint64_t mine) noexcept override {
        switch (pass_on(loop, mine)) {
        case Pass::Done:
            handed_over_.fetch_add(1, std::memory_order_relaxed);
            return true;
        case Pass::Lost:
            return true;
        case Pass::NoThread:
            break; // The request waits on the loop's time; the monitor tries again.
        }
        return false;
    }

    // -- The loop, run by its owner ------------------------------------------

    // Runs `loop` until this thread loses it, or the reactor stops and the
    // requests that have begun on it have ended.
    void own(Loop& loop) {
        std::array<epoll_event, 128> events;
        for (;;) {
            const bool stopping = stopping_.load(std::memory_order_acquire);
            if (stopping && loop.begun == 0) return;
            if (loop.nudged.load(std::memory_order_seq_cst) && loop.nudged.exchange(false, std::memory_order_seq_cst)) {
                take_unparked(loop);
            }
            const int wait = wait_time(loop, stopping);
            if (wait != 0) loop.sleeping.store(true, std::memory_order_relaxed);
            const int count = ::epoll_wait(loop.epoll.get(), events.data(), static_cast<int>(events.size()), wait);
            if (wait != 0) loop.sleeping.store(false, std::memory_order_relaxed);
            // One reading serves the round: nothing in it waits.
            const auto now = Clock::now();
            for (int i = 0; i < count; ++i) {
                const auto id = events[static_cast<std::size_t>(i)].data.u64;
                if (id == wake_id) {
                    drain(loop, now);
                } else if ((id & request_bit) != 0) {
                    if (auto* connection = loop.connections.find(id & ~(request_bit | several_bit))) {
                        const bool several = (id & several_bit) != 0;
                        descriptor_ready(loop, *connection, several ? Run::Wait::Several : Run::Wait::Descriptor);
                    }
                } else if (auto* connection = loop.connections.find(id)) {
                    readable(loop, *connection, now);
                }
            }
            loop.exchanges.trim(now);
            expire(loop, now); // After the reads: what has arrived is not late because the loop was.
            if (loops_.size() > 1 && !loop.ready.empty()) balance(loop, now);
            auto last_end = now;
            const auto look_again = now + stall_tick_ / 4;
            const auto ran = [&](std::uint64_t id, Clock::time_point end) {
                loop.cost += (end - last_end - loop.cost) / 8;
                if (loop.busy_with == 0) loop.busy_with = id;
                loop.busy_with_others |= id != loop.busy_with;
                loop.last_end = last_end = end; // Not after a round without a request: that is a pause.
            };
            // First what has begun: it holds slots that others wait for.
            for (auto left = loop.resumable; left != 0 && last_end < look_again; --left) {
                auto& connection = *loop.resumable_first;
                unlink(connection, loop.resumable_first, loop.resumable_last);
                --loop.resumable;
                note_queued(loop);
                connection.state = Connection::State::Running;
                const auto id = connection.id;
                if (!run(loop, connection)) return;
                const auto end = end_of_run(connection);
                settle(loop, connection, end);
                ran(id, end);
            }
            // At most those ready now; what they have pipelined goes behind
            // the requests of the next look at epoll, which is never far off.
            // At least one begins, even when what had begun took the round:
            // requests of many short waits would keep all others out.
            bool began = false;
            for (auto left = stopping ? 0 : loop.ready.size(); left != 0 && (!began || last_end < look_again); --left) {
                auto& connection = loop.ready.pop();
                note_queued(loop);
                if (std::exchange(connection.body_missing, false) && receive_body(loop, connection)) continue;
                connection.state = Connection::State::Running;
                const auto id = connection.id;
                began = true;
                begin(loop, connection);
                if (!run(loop, connection)) return;
                const auto end = end_of_run(connection);
                settle(loop, connection, end);
                ran(id, end);
            }
        }
    }

    static Clock::time_point end_of_run(Connection& connection) {
        const auto& exchange = *connection.exchange;
        const bool next_head = exchange.run.wait == Run::Wait::None && !connection.ended;
        return next_head ? exchange.session.head_started() : Clock::now();
    }

    static void note_queued(Loop& loop) {
        loop.queued.store(loop.ready.size() + loop.resumable, std::memory_order_relaxed);
    }

    int wait_time(const Loop& loop, bool stopping) const {
        if (loop.resumable != 0 || (!loop.ready.empty() && !stopping)) return 0;
        auto due = loop.exchanges.due();
        for (const auto* list : {&loop.idle, &loop.waiting, &loop.lingering, &loop.suspended, &loop.parked}) {
            if (!list->empty()) due = std::min(due, list->first()->due);
        }
        if (due == Clock::time_point::max()) return -1;
        const auto left = std::chrono::ceil<std::chrono::milliseconds>(due - Clock::now()).count();
        return static_cast<int>(std::clamp<std::int64_t>(left, 0, 60'000));
    }

    // In every round of the loop, and seldom more than a few comparisons.
    [[gnu::always_inline]] void expire(Loop& loop, Clock::time_point now) {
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
        while (!loop.waiting.empty() && loop.waiting.first()->due <= now) {
            auto& connection = *loop.waiting.first();
            loop.waiting.remove(connection);
            connection.state = Connection::State::Running; // In no list, if its decision is on its way to drain().
            if (!admission_->withdraw(connection)) continue;
            connection.verdict = Admission::Verdict::Refused;
            enqueue(loop, connection);
        }
        while (!loop.suspended.empty() && loop.suspended.first()->due <= now) {
            auto& connection = *loop.suspended.first();
            forget(loop, connection.exchange->run.descriptors);
            resume(loop, connection, platform::Waited::TimedOut);
        }
        while (!loop.parked.empty() && loop.parked.first()->due <= now) {
            auto& connection = *loop.parked.first();
            if (connection.exchange->run.stop_awaiting()) {
                resume(loop, connection, platform::Waited::TimedOut);
            } else {
                unlist(loop, connection); // On its way to take_unparked().
            }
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
            loop.decided_now.swap(loop.decided);
        }
        for (auto& adopted : loop.adopted_now) {
            auto& connection = *adopted;
            connection.loop = &loop;
            connection.client = &loop.clients[connection.peer];
            ++connection.client->connections;
            loop.connections.add(std::move(adopted));
            if (connection.exchange != nullptr) loop.exchanges.add(connection);
            if (connection.state == Connection::State::Queued) { // From a busy loop.
                enqueue(loop, connection);
            } else {
                await_head(loop, connection);
            }
        }
        loop.adopted_now.clear();
        for (auto* connection : loop.returned_now) settle(loop, *connection, now);
        loop.returned_now.clear();
        for (auto* connection : loop.decided_now) {
            if (connection->state == Connection::State::Waiting) loop.waiting.remove(*connection);
            enqueue(loop, *connection);
        }
        loop.decided_now.clear();
        take_unparked(loop);
    }

    // -- Requests that wait without a thread ----------------------------------

    void take_unparked(Loop& loop) {
        {
            std::lock_guard lock(loop.inbound_mutex);
            loop.unparked_now.swap(loop.unparked);
        }
        for (auto* connection : loop.unparked_now) resume(loop, *connection, platform::Waited::Ready);
        loop.unparked_now.clear();
    }

    // `wait` is the kind of wait that the descriptor was watched for. Of
    // several, the ones that did not end the wait are still watched, and may
    // report during a later one.
    void descriptor_ready(Loop& loop, Connection& connection, Run::Wait wait) {
        if (connection.state == Connection::State::Suspended && connection.exchange->run.wait == wait) {
            resume(loop, connection, platform::Waited::Ready);
        }
    }

    // Waits for what the request has suspended itself for.
    void await(Loop& loop, Connection& connection) {
        auto& run = connection.exchange->run;
        loop.suspensions.store(loop.suspensions.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
        connection.state = Connection::State::Suspended;
        if (run.wait != Run::Wait::Unpark) {
            // Reported once. The descriptor then stays with epoll, asleep, for
            // the next wait of whichever request has it; closing it removes it.
            const auto id = connection.id | request_bit | (run.wait == Run::Wait::Several ? several_bit : 0);
            const auto epoll = loop.epoll.get();
            for (std::size_t i = 0; i < run.descriptors.size(); ++i) {
                const auto& wait = run.descriptors[i];
                epoll_event event{};
                event.events = static_cast<std::uint32_t>(wait.events) | EPOLLONESHOT; // EPOLLIN is POLLIN, and so on.
                event.data.u64 = id;
                const auto set = [&](int how) { return ::epoll_ctl(epoll, how, wait.descriptor, &event) == 0; };
                if (wait.fresh ? set(EPOLL_CTL_ADD) || (errno == EEXIST && set(EPOLL_CTL_MOD))
                               : set(EPOLL_CTL_MOD) || (errno == ENOENT && set(EPOLL_CTL_ADD))) {
                    continue;
                }
                forget(loop, run.descriptors.first(i));
                resume(loop, connection, platform::Waited::NotHere);
                return;
            }
        } else if (!run.await_unpark()) {
            resume(loop, connection, platform::Waited::Ready);
            return;
        }
        run.listed = true;
        list_of(loop, run).insert(connection, run.until);
        loop.asleep.store(loop.asleep.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    }

    static void forget(Loop& loop, std::span<const platform::DescriptorWait> descriptors) {
        epoll_event event{};
        for (const auto& wait : descriptors) {
            (void)::epoll_ctl(loop.epoll.get(), EPOLL_CTL_DEL, wait.descriptor, &event);
        }
    }

    static WaitList& list_of(Loop& loop, const Run& run) {
        return run.wait == Run::Wait::Unpark ? loop.parked : loop.suspended;
    }

    static void unlist(Loop& loop, Connection& connection) {
        auto& run = connection.exchange->run;
        if (!std::exchange(run.listed, false)) return;
        list_of(loop, run).remove(connection);
        loop.asleep.store(loop.asleep.load(std::memory_order_relaxed) - 1, std::memory_order_relaxed);
    }

    // The request's wait is over: it goes on when its turn comes.
    void resume(Loop& loop, Connection& connection, platform::Waited how) {
        unlist(loop, connection);
        connection.exchange->run.ended = how;
        connection.state = Connection::State::Resumable;
        link_back(connection, loop.resumable_first, loop.resumable_last);
        ++loop.resumable;
        note_queued(loop);
    }

    void readable(Loop& loop, Connection& connection, Clock::time_point now) {
        switch (connection.state) {
        case Connection::State::Queued:
            return;
        case Connection::State::Waiting:
        case Connection::State::Running:
        case Connection::State::Suspended:
        case Connection::State::Resumable:
            // It waits for a slot, or its request has begun and not ended. Its input stays in the socket; without this, epoll would
            // report it over and over. settle() watches it again.
            unwatch(loop, connection);
            return;
        case Connection::State::Idle: {
            if (connection.exchange == nullptr) loop.exchanges.attach(connection, handler_);
            auto& session = connection.exchange->session;
            const auto count = tcp_io::receive(connection.stream.descriptor(), session.input_space());
            if (count > 0) {
                session.received(static_cast<std::size_t>(count));
                next_head(loop, connection, now);
                return;
            }
            if (count < 0 && (tcp_io::interrupted() || tcp_io::would_block())) {
                return;
            }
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
        const auto step = connection.exchange->session.advance_head();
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
        if (admission_ == nullptr || connection.rejected) {
            enqueue(loop, connection);
            return;
        }
        admission_->received();
        connection.received = true;
        admit(loop, connection);
    }

    // Asks for the slot of a request that has been received, once its body,
    // if it has one, has begun. A body that has not is waited for by a thread
    // (S-15), and its handler asks then: the loop comes to such a request
    // before the client's others, which cost it more.
    void admit(Loop& loop, Connection& connection) {
        auto& session = connection.exchange->session;
        const auto body = session.advance_body();
        if (body != ConnectionSession::BodyStep::Started) {
            connection.body_missing = body == ConnectionSession::BodyStep::NeedInput;
            enqueue(loop, connection, connection.body_missing);
            return;
        }
        const auto verdict = admission_->admit(session.request(), connection.peer, connection);
        if (!verdict) { // decided() may have run already: drain() comes after this.
            connection.state = Connection::State::Waiting;
            loop.waiting.insert(connection, connection.ready_at + connection.accepted.limits().request_timeout -
                                                host_deadline_margin);
            return;
        }
        connection.verdict = *verdict;
        enqueue(loop, connection);
    }

    // For a queued request without its body's first byte: whether that has
    // come meanwhile, so that the request has been admitted like the others.
    bool receive_body(Loop& loop, Connection& connection) {
        auto& session = connection.exchange->session;
        const auto count = tcp_io::receive(connection.stream.descriptor(), session.input_space());
        if (count <= 0) return false;
        session.received(static_cast<std::size_t>(count));
        admit(loop, connection);
        return true;
    }

    // The connection is in no list.
    void enqueue(Loop& loop, Connection& connection, bool before_its_clients_others = false) {
        connection.state = Connection::State::Queued;
        loop.ready.push(connection, before_its_clients_others);
        note_queued(loop);
    }

    // -- Balance -------------------------------------------------------------

    // Gives connections with requests to loops that sleep, when
    // - this one is behind by more than a move costs,
    // - others of its connections wait for slots, which its queue may hold while the other loop, whose
    //   connections wait as well, has nothing to run, or
    // - it has long gone from one connection to the next without a pause: then one is always waiting, though
    //   the loop may never see two at once.
    void balance(Loop& loop, Clock::time_point now) {
        constexpr auto gap = std::chrono::microseconds(20);
        constexpr auto behind = std::chrono::microseconds(100);
        const auto begin = [&] {
            loop.busy_since = now;
            loop.busy_with = 0;
            loop.busy_with_others = false;
        };
        if (now - loop.last_end > gap) begin();
        const auto others = static_cast<std::int64_t>(loop.ready.size() - 1);
        const bool queue_too_long = others != 0 && (loop.cost * others >= behind || !loop.waiting.empty());
        if (!queue_too_long && !(loop.busy_with_others && now - loop.busy_since >= 2 * stall_tick_)) return;
        const auto sleeping = std::ranges::count_if(
            loops_, [](const auto& other) { return other->sleeping.load(std::memory_order_relaxed); });
        if (sleeping == 0) return;
        const auto share = std::max<std::size_t>(1, loop.ready.size() / (static_cast<std::size_t>(sleeping) + 1));
        for (auto& other : loops_) {
            if (loop.ready.empty()) break;
            if (other->sleeping.load(std::memory_order_relaxed) &&
                other->sleeping.exchange(false, std::memory_order_relaxed)) {
                give_away(loop, *other, std::min(share, loop.ready.size()));
            }
        }
        begin();
    }

    void give_away(Loop& loop, Loop& other, std::size_t count) {
        other.assigned.fetch_add(count, std::memory_order_relaxed);
        for (auto i = count; i != 0; --i) {
            auto& connection = loop.ready.pop_last();
            unwatch(loop, connection);
            loop.exchanges.leave(connection);
            loop.adopted_now.push_back(remove(loop, connection));
        }
        note_queued(loop);
        moved_.fetch_add(count, std::memory_order_relaxed);
        {
            std::lock_guard lock(other.inbound_mutex);
            std::ranges::move(loop.adopted_now, std::back_inserter(other.adopted));
        }
        loop.adopted_now.clear();
        other.signal();
    }

    // The connection is in no list.
    void await_head(Loop& loop, Connection& connection) {
        if (!watch(loop, connection)) {
            close(loop, connection);
            return;
        }
        connection.state = Connection::State::Idle;
        if (connection.exchange != nullptr) {
            connection.due = connection.exchange->session.head_deadline();
            loop.exchanges.idles();
        }
        loop.idle.insert(connection, connection.due);
    }

    // Prepares the request of the queued head of `connection`.
    void begin(Loop& loop, Connection& connection) {
        ++loop.begun;
        auto& run = connection.exchange->run;
        run.begin(*this, loop);
        if (!request_stacks_) return;
        if (loop.stacks.empty()) {
            try {
                run.stack = std::make_unique<RequestStack>();
            } catch (const std::exception&) {
                return; // It runs on the thread's stack, and waits there.
            }
        } else {
            run.stack = std::move(loop.stacks.back());
            loop.stacks.pop_back();
        }
        run.stack->prepare([](void* argument) noexcept {
            auto& request = *static_cast<Connection*>(argument);
            static_cast<Impl*>(request.exchange->run.giver)->serve(request);
        }, &connection);
    }

    // Runs the request of `connection` until it ends or waits. False when this
    // thread no longer owns the loop: the connection has then been returned
    // to it.
    bool run(Loop& loop, Connection& connection) {
        auto& run = connection.exchange->run;
        const auto mine = loop.turn.load(std::memory_order_relaxed) + 1;
        run.turn = mine;
        run.left = false;
        // Sequentially consistent, with the monitor's store of
        // `monitor_idle_` and its look at the turns: either the monitor
        // sees this turn or this thread sees that it sleeps.
        loop.turn.store(mine, std::memory_order_seq_cst);
        if (monitor_idle_.load(std::memory_order_seq_cst)) wake_monitor();
        platform::blocking_hook = &run;
        if (run.stack != nullptr) (void)run.stack->resume();
        else serve(connection);
        platform::blocking_hook = nullptr;
        auto expected = mine;
        if (!run.left && loop.turn.compare_exchange_strong(expected, mine + 1, std::memory_order_acq_rel)) return true;
        {
            std::lock_guard lock(loop.inbound_mutex);
            loop.returned.push_back(&connection);
        }
        loop.signal();
        return false;
    }

    // The whole request, on the stack it has been given.
    void serve(Connection& connection) noexcept {
        auto& exchange = *connection.exchange;
        std::optional<ConnectionEnd> end;
        try {
            end = connection.rejected
                ? exchange.session.reject(connection.stream)
                : exchange.session.serve_request(connection.stream, exchange.respond, connection.ready_at);
        } catch (...) {
            end = ConnectionEnd::StreamFailure;
        }
        abandon(connection); // If it failed before its handler.
        connection.ended = end.has_value();
    }

    // Undoes received() and admit() for a request that did not reach its handler.
    void abandon(Connection& connection) {
        if (!std::exchange(connection.received, false)) return;
        admission_->abandon(connection.peer, std::exchange(connection.verdict, Admission::Verdict::Handler));
    }

    // After a run: the request's wait, or after its end the next head, the
    // wait before the close, or the close.
    void settle(Loop& loop, Connection& connection, Clock::time_point now) {
        auto& exchange = *connection.exchange;
        if (exchange.run.wait != Run::Wait::None) {
            await(loop, connection);
            return;
        }
        --loop.begun;
        if (auto stack = std::move(exchange.run.stack)) {
            // As many again as wait now, and a few.
            if (loop.stacks.size() < loop.begun + kept_stacks) {
                stack->trim();
                loop.stacks.push_back(std::move(stack));
            }
        }
        if (!connection.ended) {
            next_head(loop, connection, exchange.session.head_started());
        } else if (connection.stream.lingering() && watch(loop, connection)) {
            loop.exchanges.detach(connection);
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
        loop.exchanges.detach(connection);
        remove(loop, connection);
    }

    std::unique_ptr<Connection> remove(Loop& loop, Connection& connection) {
        if (--connection.client->connections == 0) loop.clients.erase(connection.peer);
        connection.client = nullptr;
        loop.assigned.fetch_sub(1, std::memory_order_relaxed);
        return loop.connections.remove(connection);
    }

    // -- Threads -------------------------------------------------------------

    static constexpr std::size_t kept_stacks = 16;

    enum class Pass { Done, Lost, NoThread };

    // Gives `loop` to a spare thread if it is still in the turn `mine`.
    Pass pass_on(Loop& loop, std::uint64_t mine) noexcept {
        // The thread first: a loop must never be left without an owner.
        if (!reserve_spare()) return Pass::NoThread;
        // Sequentially consistent, for Run::unpark().
        if (!loop.turn.compare_exchange_strong(mine, mine + 1, std::memory_order_seq_cst)) {
            {
                std::lock_guard lock(spares_mutex_);
                --reserved_;
                if (stopping_.load(std::memory_order_relaxed)) wake_spares();
            }
            return Pass::Lost;
        }
        give(loop);
        return Pass::Done;
    }

    void give(Loop& loop) noexcept {
        {
            std::lock_guard lock(spares_mutex_);
            vacant_.push_back(&loop);
            wake_spare();
        }
    }

    // The last to have waited: its caches are the warmest, and the loops stay
    // with few threads, each of which keeps memory of its own in malloc. One
    // that has just started may come first; the woken thread then waits on.
    // Both hold spares_mutex_.
    void wake_spare() noexcept {
        if (last_waiting_ != nullptr) last_waiting_->wake.notify_one();
    }
    void wake_spares() noexcept {
        for (auto* spare = first_waiting_; spare != nullptr; spare = spare->next) spare->wake.notify_one();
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
            // At the end too, a loop that is about to be given away needs its thread.
            const auto wanted = [this] {
                return !vacant_.empty() || (stopping_.load(std::memory_order_relaxed) && parked_ > reserved_);
            };
            if (!wanted()) {
                WaitingSpare me;
                link_back(me, first_waiting_, last_waiting_);
                me.wake.wait(lock, wanted);
                unlink(me, first_waiting_, last_waiting_);
            }
            --parked_;
            if (vacant_.empty()) break;
            auto& loop = *vacant_.front();
            vacant_.pop_front();
            --reserved_;
            if (!vacant_.empty()) wake_spare(); // The same thread may have been woken for both.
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
        if (loop.queued.load(std::memory_order_relaxed) != 0 || loop.nudged.load(std::memory_order_relaxed)) return true;
        // Their waits have deadlines of their own.
        if (loop.asleep.load(std::memory_order_relaxed) != 0) return true;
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
        while (!monitor_stops_.load(std::memory_order_acquire)) {
            if (quiet >= quiet_ticks) {
                monitor_idle_.store(true, std::memory_order_seq_cst);
                if (!any_running()) {
                    monitor_wake_.wait(lock, [this] {
                        return !monitor_idle_.load(std::memory_order_seq_cst) || monitor_stops_.load(std::memory_order_acquire);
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
            std::lock_guard lock(spares_mutex_);
            stopping_.store(true, std::memory_order_release);
            wake_spares();
        }
        for (auto& loop : loops_) loop->signal();
        const auto wait_for_threads = [this] {
            std::unique_lock lock(spares_mutex_);
            all_finished_.wait(lock, [this] { return threads_.empty(); });
        };
        // The monitor stays until the requests have ended: one that runs for
        // long must not keep a loop from those that wait on it.
        wait_for_threads();
        {
            std::lock_guard lock(monitor_mutex_);
            monitor_stops_.store(true, std::memory_order_release);
        }
        monitor_wake_.notify_all();
        if (monitor_.joinable()) monitor_.join();
        wait_for_threads(); // It may have started a last one, for a loop it then did not get.
        for (auto& thread : finished_) thread.join();
        finished_.clear();
        if (admission_ == nullptr) return;
        // The requests that were waiting or queued.
        const auto drop = [this](Connection& connection) {
            if (connection.state == Connection::State::Waiting) (void)admission_->withdraw(connection);
            abandon(connection);
        };
        for (auto& loop : loops_) {
            for (auto& connection : loop->adopted) drop(*connection);
            loop->connections.each(drop);
        }
    }

    const Handler handler_;
    Admission* const admission_;
    const std::chrono::microseconds stall_tick_;
    const bool request_stacks_;
    const std::size_t kept_spares_;
    ExchangeStore exchanges_; // Outlives the loops' connections.
    std::vector<std::unique_ptr<Loop>> loops_;
    std::atomic<std::size_t> next_loop_{0};
    std::atomic<bool> stopping_{false};
    std::atomic<bool> monitor_stops_{false};
    std::atomic<std::uint64_t> handed_over_{0};
    std::atomic<std::uint64_t> taken_over_{0};
    std::atomic<std::uint64_t> moved_{0};

    mutable std::mutex spares_mutex_;
    struct WaitingSpare {
        std::condition_variable wake;
        WaitingSpare* previous = nullptr;
        WaitingSpare* next = nullptr;
    };
    WaitingSpare* first_waiting_ = nullptr;
    WaitingSpare* last_waiting_ = nullptr; // The last to have come.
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
