#include "blocking_pool.hpp"

#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

#ifdef __linux__
#include <unistd.h>
#endif

namespace neura::nvm {

struct BlockingPool::Job {
    Job(Work work, HostValue input, std::optional<Clock::time_point> deadline
#ifdef __linux__
        , std::unique_ptr<PhysicalWake> wake
#endif
        ) : work(work), input(std::move(input)), deadline(deadline)
#ifdef __linux__
          , physical_wake(std::move(wake))
#endif
    {}

    // Requires mutex. Store a terminal bit independently of Result, since
    // taking the answer must not reopen a cancelled/consumed job.
    void publish(Outcome outcome, std::optional<HostCompletion>&& answer = std::nullopt) {
        if (settled) return;
        result.emplace(Result{outcome, std::move(answer)});
        settled = true;
        signal->signal();
    }
    void expire() {
        if (!settled && deadline && Clock::now() >= *deadline) publish(Outcome::Expired);
    }

    // Under job mutex, and only after the outcome publication decision.
    // A cancelled/expired job still needs this independent terminal wake.
    void finish_physical() noexcept {
        finished = true;
#ifdef __linux__
        if (physical_wake) physical_wake->notify();
#endif
    }

    const Work work;
    HostValue input;
    const std::optional<Clock::time_point> deadline;
#ifdef __linux__
    const std::unique_ptr<PhysicalWake> physical_wake;
#endif
    const std::shared_ptr<ExternalSignal> signal = std::make_shared<ExternalSignal>();
    std::mutex mutex;
    std::optional<Result> result;
    bool settled = false;
    bool finished = false;
};

struct BlockingPool::Queue {
    explicit Queue(std::size_t capacity) : capacity(capacity) {}
    const std::size_t capacity;
#ifdef __linux__
    const pid_t owner = ::getpid();
#endif
    std::mutex mutex;
    std::mutex joining;
    std::condition_variable ready;
    std::deque<std::shared_ptr<Job>> pending;
    std::vector<std::thread> workers;
    bool stopped = false;
};

BlockingPool::BlockingPool(std::size_t workers, std::size_t queue_capacity) {
    if (!workers || !queue_capacity) throw std::invalid_argument("blocking pool needs positive capacities");
    queue_ = std::make_unique<Queue>(queue_capacity);
    queue_->workers.reserve(workers);
    try {
        for (std::size_t i = 0; i < workers; ++i) queue_->workers.emplace_back([this] { run(); });
    } catch (...) {
        shutdown();
        throw;
    }
}

BlockingPool::~BlockingPool() { shutdown(); }

bool BlockingPool::belongs_to_current_process() const noexcept {
#ifdef __linux__
    return queue_->owner == ::getpid();
#else
    return true; // This build does not expose Linux DNS pool attachment.
#endif
}

BlockingPool::Submission BlockingPool::submit(Work work, HostValue input, std::optional<Clock::time_point> deadline) {
#ifdef __linux__
    return submit_impl(work,std::move(input),deadline,{});
}

BlockingPool::Submission BlockingPool::submit_impl(Work work,HostValue input,std::optional<Clock::time_point> deadline,
                                                    std::unique_ptr<PhysicalWake> wake) {
#endif
    if (!work) return {Admission::Invalid, {}};
    std::lock_guard lock(queue_->mutex);
    if (queue_->stopped) return {Admission::Stopped, {}};
    if (deadline && Clock::now() >= *deadline) return {Admission::Expired, {}};
    if (queue_->pending.size() >= queue_->capacity) return {Admission::Full, {}};
    auto job = std::make_shared<Job>(work, std::move(input), deadline
#ifdef __linux__
        , std::move(wake)
#endif
    );
    queue_->pending.push_back(job);
    queue_->ready.notify_one();
    return {Admission::Accepted, Ticket(std::move(job))};
}

void BlockingPool::shutdown() {
    // Serialize shutdown and join outside the queue lock. State transitions
    // needing both locks acquire queue then job, never the other way round.
    std::lock_guard joining(queue_->joining);
    {
        std::lock_guard lock(queue_->mutex);
        queue_->stopped = true;
        for (const auto& job : queue_->pending) {
            std::lock_guard state(job->mutex);
            job->input = {};
            job->expire();
            job->publish(Outcome::Stopped);
            job->finish_physical();
        }
        queue_->pending.clear();
    }
    queue_->ready.notify_all();
    for (auto& worker : queue_->workers) if (worker.joinable()) worker.join();
}

void BlockingPool::run() {
    for (;;) {
        std::shared_ptr<Job> job;
        {
            std::unique_lock lock(queue_->mutex);
            queue_->ready.wait(lock, [this] { return queue_->stopped || !queue_->pending.empty(); });
            if (queue_->stopped) return;
            job = std::move(queue_->pending.front());
            queue_->pending.pop_front();
            std::lock_guard state(job->mutex);
            job->expire();
            if (job->settled) {
                job->input = {};
                job->finish_physical();
                continue;
            }
            // Passing this check commits the start, including when a
            // shutdown/cancel immediately follows before work() is entered.
        }
        std::optional<HostCompletion> answer;
        try {
            answer = job->work(std::move(job->input));
        } catch (...) {
            // Exceptions never cross the worker boundary. Preserve the
            // distinction from an ordinary host provider error.
        }
        std::lock_guard state(job->mutex);
        job->input = {};
        job->expire();
        job->publish(answer ? Outcome::Completed : Outcome::WorkerFailure, std::move(answer));
        job->finish_physical();
    }
}

std::optional<BlockingPool::Result> BlockingPool::Ticket::take() const {
    std::lock_guard state(job_->mutex);
    job_->expire();
    return std::exchange(job_->result, std::nullopt);
}

void BlockingPool::Ticket::cancel() const {
    std::lock_guard state(job_->mutex);
    job_->expire();
    job_->publish(Outcome::Cancelled);
}

bool BlockingPool::Ticket::physically_finished() const {
    std::lock_guard state(job_->mutex);
    return job_->finished;
}

ExternalWait BlockingPool::Ticket::wait_source() const { return ExternalWait{job_->signal}; }

} // namespace neura::nvm
