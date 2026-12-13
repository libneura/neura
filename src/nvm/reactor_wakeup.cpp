#include "reactor_wakeup.hpp"

#ifdef __linux__

#include <cerrno>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <system_error>
#include <vector>
#include <sys/eventfd.h>
#include <unistd.h>

namespace neura::nvm {

struct ReactorWakeup::State {
    static constexpr auto none = std::numeric_limits<std::uint32_t>::max();
    struct Slot {
        std::uint64_t generation = 0;
        std::uint32_t before = none;
        std::uint32_t after = none;
        bool active = false;
        bool queued = false;
    };

    explicit State(std::uint32_t capacity) : slots(capacity) {
        free.reserve(capacity);
        for (auto i = capacity; i > 0; --i) free.push_back(i - 1);
        fd = ::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
        if (fd < 0) throw std::system_error(errno, std::generic_category(), "create reactor eventfd");
    }
    ~State() { ::close(fd); }

    // All queue and counter transitions use the same lock. The counter is
    // level-triggered and stays nonzero until the queue is empty. EINTR
    // retries do not increase the number of reads/writes that make progress.
    void signal() noexcept {
        int result;
        do { result = ::eventfd_write(fd, 1); } while (result < 0 && errno == EINTR);
        // This fd stays pinned (and caller must not close or write it).
        if (result < 0 && errno != EAGAIN) std::terminate();
    }
    void clear_signal() noexcept {
        eventfd_t value;
        int result;
        do { result = ::eventfd_read(fd, &value); } while (result < 0 && errno == EINTR);
        if (result < 0 && errno != EAGAIN) std::terminate();
    }

    void unlink(std::uint32_t index) {
        auto& slot = slots[index];
        if (slot.before == none) head = slot.after;
        else slots[slot.before].after = slot.after;
        if (slot.after == none) tail = slot.before;
        else slots[slot.after].before = slot.before;
        slot.before = slot.after = none;
        slot.queued = false;
    }

    bool live(const Key& key, const std::shared_ptr<State>& run) const {
        return !closed && !key.run_.owner_before(run) && !run.owner_before(key.run_) &&
               key.slot_ < slots.size() && slots[key.slot_].active &&
               slots[key.slot_].generation == key.generation_;
    }

    std::mutex mutex;
    std::vector<Slot> slots;
    std::vector<std::uint32_t> free;
    std::uint32_t head = none;
    std::uint32_t tail = none;
    bool closed = false;
    int fd = -1;
};

ReactorWakeup::ReactorWakeup(std::uint32_t capacity) {
    if (capacity == 0 || capacity > maximum_capacity)
        throw std::invalid_argument("reactor wakeup capacity outside supported range");
    run_ = std::make_shared<State>(capacity);
}

ReactorWakeup::~ReactorWakeup() { close(); }

bool ReactorWakeup::Key::operator==(const Key& other) const noexcept {
    return slot_ == other.slot_ && generation_ == other.generation_ &&
           !run_.owner_before(other.run_) && !other.run_.owner_before(run_);
}

bool ReactorWakeup::Key::operator<(const Key& other) const noexcept {
    if (run_.owner_before(other.run_)) return true;
    if (other.run_.owner_before(run_)) return false;
    if (slot_ != other.slot_) return slot_ < other.slot_;
    return generation_ < other.generation_;
}

int ReactorWakeup::Watch::descriptor() const noexcept { return run_->fd; }

std::optional<ReactorWakeup::Publisher> ReactorWakeup::subscribe() {
    std::lock_guard lock(run_->mutex);
    if (run_->closed || run_->free.empty()) return std::nullopt;
    const auto index = run_->free.back();
    run_->free.pop_back();
    auto& slot = run_->slots[index];
    slot.active = true;
    ++slot.generation; // A retired maximum-generation slot is never recycled.
    return Publisher(Key(run_, index, slot.generation));
}

ReactorWakeup::Publish ReactorWakeup::Publisher::notify() const {
    auto run = key_.run_.lock();
    if (!run) return Publish::Closed;
    std::lock_guard lock(run->mutex);
    if (run->closed) return Publish::Closed;
    if (!run->live(key_, run)) return Publish::Retired;
    auto& slot = run->slots[key_.slot_];
    if (slot.queued) return Publish::Coalesced;
    slot.before = run->tail;
    if (run->tail != State::none) run->slots[run->tail].after = key_.slot_;
    else {
        run->head = key_.slot_;
        run->signal();
    }
    run->tail = key_.slot_;
    slot.queued = true;
    return Publish::Queued;
}

bool ReactorWakeup::retire(const Key& key) {
    std::lock_guard lock(run_->mutex);
    if (!run_->live(key, run_)) return false;
    auto& slot = run_->slots[key.slot_];
    if (slot.queued) {
        run_->unlink(key.slot_);
        if (run_->head == State::none) run_->clear_signal();
    }
    slot.active = false;
    if (slot.generation != std::numeric_limits<std::uint64_t>::max()) run_->free.push_back(key.slot_);
    return true;
}

bool ReactorWakeup::active(const Key& key) const {
    std::lock_guard lock(run_->mutex);
    return run_->live(key, run_);
}

ReactorWakeup::Batch ReactorWakeup::drain(std::span<Key> output) {
    std::lock_guard lock(run_->mutex);
    if (run_->closed) return {0, true};
    std::size_t count = 0;
    while (count < output.size() && run_->head != State::none) {
        const auto current = run_->head;
        output[count++] = Key(run_, current, run_->slots[current].generation);
        run_->unlink(current);
    }
    if (count && run_->head == State::none) run_->clear_signal();
    return {count, false};
}

void ReactorWakeup::close() {
    std::lock_guard lock(run_->mutex);
    if (run_->closed) return;
    run_->closed = true;
    if (run_->head == State::none) run_->signal();
    run_->head = run_->tail = State::none;
}

} // namespace neura::nvm

#endif // __linux__
