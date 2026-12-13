#pragma once

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <mutex>
#include <optional>
#include <vector>

namespace neura::nvm {

// Internal scheduler substrate, not an execution mode. The caller owns the
// worker threads and task payloads. Use one thread per worker index and join
// those threads, and quiesce all producers, before destroying the coordinator.
class ParallelWorkers {
public:
    struct Task {
        std::size_t slot;
        std::uint64_t generation;
        std::uint64_t payload;
        std::uint64_t incarnation;
        bool operator==(const Task&) const = default;
    };

    struct Wait {
        Task task;
        std::uint64_t operation;
    };

    // Stable task identity plus this one execution tenure. Previous owners
    // cannot publish or complete a continuation after it was handed back,
    // even if the same native worker later reacquires the same Task.
    struct Claim {
        Task task;
        std::uint64_t tenure;
    };

    // Capacity bounds all live slots, including parked and running work.
    ParallelWorkers(std::size_t workers, std::size_t capacity);

    // External work is queued FIFO. A running worker may submit locally.
    // The caller publishes the payload (identified by a caller-owned ID)
    // before submission; another worker may take it before submit returns.
    std::optional<Task> submit(std::uint64_t payload);
    std::optional<Task> submit_local(std::size_t worker, std::uint64_t payload);

    // Returns no task once stopped. A worker may not take again before it has
    // relinquished its previous task. A concurrent take on the same index
    // is rejected even when the first caller has not yet claimed a task.
    // All worker indices are zero-based.
    std::optional<Task> take(std::size_t worker);
    std::optional<Claim> take_claim(std::size_t worker);
    bool complete(std::size_t worker, Task task);
    bool complete_claim(std::size_t worker, Claim claim);

    // Put the *same* task at the tail of its former owner's local queue.
    // This neither allocates a new logical job nor consumes extra capacity.
    // On success the old owner must not access the continuation again.
    bool yield_local(std::size_t worker, Claim claim);

    // First arm a wait while still running. A notification can be retained but
    // cannot enqueue the task until its worker commits the park. Do not touch
    // the task's execution state after a successful commit.
    std::optional<Wait> arm_wait(std::size_t worker, Task task);
    bool commit_park(std::size_t worker, Wait wait);
    bool notify(Wait wait);

    // Terminal stop, not graceful drain: close admission, discard queued and
    // parked tickets, and wake idle workers. In-flight workers may complete
    // their tickets, or release them by committing an already armed wait.
    // Payload teardown and external resource cancellation belong to the caller.
    void stop();

private:
    static constexpr auto empty = std::numeric_limits<std::size_t>::max();
    static constexpr unsigned max_local_streak = 8;
    enum class State { Free, Runnable, Running, Parking, Parked };
    struct Slot {
        State state = State::Free;
        std::uint64_t generation = 0;
        std::uint64_t payload = 0;
        std::uint64_t operation = 0;
        std::uint64_t tenure = 0;
        std::size_t next = empty;
        std::size_t worker = empty;
        bool notified = false;
    };
    struct Queue {
        std::size_t head = empty;
        std::size_t tail = empty;
    };
    struct Worker {
        Queue local;
        std::size_t current = empty;
        std::size_t victim = 0;
        unsigned local_streak = 0;
        bool taking = false;
    };

    // The same mutex protects admission, queue membership, ownership, wait
    // state and worker sleep. There are no callbacks or allocation under it.
    std::mutex mutex_;
    std::condition_variable ready_;
    const std::uint64_t incarnation_;
    std::vector<Slot> slots_;
    std::vector<Worker> workers_;
    std::vector<std::size_t> free_;
    Queue injection_;
    std::size_t runnable_ = 0;
    std::uint64_t serial_ = 0;
    bool stopped_ = false;

    void push(Queue& queue, std::size_t slot);
    std::size_t pop(Queue& queue);
    std::optional<Task> admit(Queue& queue, std::uint64_t payload);
    void release(std::size_t slot);
    Task ticket(std::size_t slot) const;
    bool valid(Task task) const;
    bool owned(std::size_t worker, Task task) const;
    bool owned(std::size_t worker, Claim claim) const;
    bool complete_owned(std::size_t worker, Task task);
};

} // namespace neura::nvm
