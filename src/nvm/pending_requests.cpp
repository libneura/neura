#include "driver.hpp"
#include "environment.hpp"

#include "platform/blocking_hook.hpp"

#include "providers.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <climits>
#include <set>
#include <span>
#include <stdexcept>
#include <thread>

#ifdef _WIN32
#include "platform/windows.hpp"

#include <map>
#include <system_error>

// WSAPoll. neura_wait_source_tests compiles this file without the platform
// library, which links Winsock for the rest of the NVM.
#pragma comment(lib, "ws2_32.lib")
#else
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <map>
#include <poll.h>
#include <string_view>
#include <unistd.h>
#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__) || defined(__DragonFly__)
#include <fcntl.h>
#include <sys/event.h>
#define NEURA_HAS_KQUEUE 1
#endif
#ifdef __linux__
#include <linux/io_uring.h>
#include <linux/time_types.h>
#include <sys/epoll.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#endif
#endif

namespace neura::nvm {
namespace {

constexpr std::int64_t none = PendingOperation::no_deadline;
constexpr int retry_ms = 1;
// The no-spin guard: each attempt in a row that only a wake-up caused and that
// did not finish doubles the time before the next wake-up counts, from 1 ms to
// 32 ms. A provider whose wake_at keeps answering "now" while its attempts
// cannot finish then costs at most about 1,000 attempts a second, and about
// 31 once the guard has stepped up, instead of a busy wait. Readiness of its
// wait source and its deadline still attempt it at once.
constexpr std::chrono::milliseconds first_wake_backoff{1};
constexpr int wake_backoff_steps = 6;

// Round up so the clock has reached the deadline when the wait returns.
int milliseconds_until(std::int64_t deadline, std::int64_t now) {
    if (deadline <= now) return 0;
    const auto nanos = static_cast<std::uint64_t>(deadline) - static_cast<std::uint64_t>(now);
    const auto milliseconds = nanos / 1'000'000 + (nanos % 1'000'000 != 0 ? 1 : 0);
    return static_cast<int>(std::min<std::uint64_t>(milliseconds, INT_MAX));
}

void pause_briefly() { std::this_thread::sleep_for(std::chrono::milliseconds(retry_ms)); }

bool waits_natively(const WaitSource& source) {
    if (const auto* posix = std::get_if<PosixWait>(&source)) return posix->current().descriptor >= 0;
    return std::holds_alternative<WindowsWait>(source);
}

#ifdef _WIN32

void check_wait_result(DWORD result, DWORD count) {
    if (result == WAIT_FAILED) {
        throw std::system_error(static_cast<int>(::GetLastError()), std::system_category(), "waiting for host handles");
    }
    if (result != WAIT_TIMEOUT && result >= WAIT_OBJECT_0 + count) {
        throw std::logic_error("a host wait needs a level-signaled Windows handle");
    }
}

// Called by the thread pool when a handle beyond the first wait set is
// signaled: wakes the wait through the fan-in event.
VOID CALLBACK wake_fan_in(PVOID event, BOOLEAN) { ::SetEvent(static_cast<HANDLE>(event)); }

// The Windows waits (W14): sockets of PosixWait interests through WSAPoll,
// handles of WindowsWait sources through WaitForMultipleObjects. A wait with
// both alternates between them in slices of retry_ms. Readiness is
// level-triggered, as poll(2) reports it.
class NativeWaits {
public:
    // A PosixWait names a SOCKET on Windows.
    std::size_t add(PosixWait::Interest source, const PosixWait* = nullptr) {
        const auto socket = static_cast<SOCKET>(source.descriptor);
        const short wanted = source.events == PosixWait::Events::Read    ? POLLRDNORM
                             : source.events == PosixWait::Events::Write ? POLLWRNORM
                                                                         : POLLRDNORM | POLLWRNORM;
        // Each socket occurs once in the poll set, asked for every event
        // that a request waits for.
        const auto [at, inserted] = socket_slots_.emplace(socket, sockets_.size());
        if (inserted) sockets_.push_back(WSAPOLLFD{socket, 0, 0});
        sockets_[at->second].events = static_cast<short>(sockets_[at->second].events | wanted);
        slots_.push_back({false, at->second, wanted});
        return slots_.size() - 1;
    }

    std::size_t add(WindowsWait source) {
        // Each handle occurs once, even if more than one request waits for it.
        const auto [at, inserted] = handle_slots_.emplace(source.handle, handles_.size());
        if (inserted) handles_.push_back(source.handle);
        slots_.push_back({true, at->second, 0});
        return slots_.size() - 1;
    }

    // Forgets every interest.
    void clear() {
        sockets_.clear();
        socket_slots_.clear();
        socket_ready_.clear();
        handles_.clear();
        handle_slots_.clear();
        handle_ready_.clear();
        slots_.clear();
    }

    void wait(int timeout_ms, IoBackend) {
        socket_ready_.assign(sockets_.size(), 0);
        handle_ready_.assign(handles_.size(), false);
        if (handles_.empty()) {
            if (!sockets_.empty()) poll_sockets(timeout_ms);
            return;
        }
        if (sockets_.empty()) {
            wait_handles(timeout_ms);
            return;
        }
        // Neither wait can include the other's objects without changing the
        // sockets (WSAEventSelect makes them nonblocking and edge-triggered),
        // so they take turns.
        const auto start = std::chrono::steady_clock::now();
        for (;;) {
            if (poll_sockets(0)) {
                wait_handles(0);
                return;
            }
            int slice = retry_ms;
            if (timeout_ms >= 0) {
                const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                                         std::chrono::steady_clock::now() - start)
                                         .count();
                if (elapsed >= timeout_ms) {
                    wait_handles(0);
                    return;
                }
                slice = static_cast<int>(std::min<std::int64_t>(slice, timeout_ms - elapsed));
            }
            if (wait_handles(slice)) {
                poll_sockets(0);
                return;
            }
        }
    }

    bool ready(std::size_t index) const {
        const auto& slot = slots_[index];
        if (slot.handle) return handle_ready_[slot.index];
        // An error, a hang-up or an invalid socket is ready too: the attempt
        // reports it, as after poll(2).
        constexpr short failures = POLLERR | POLLHUP | POLLNVAL;
        return (socket_ready_[slot.index] & (slot.events | failures)) != 0;
    }

private:
    struct Slot {
        bool handle = false;
        std::size_t index = 0;
        short events = 0;
    };

    // Fills socket_ready_; true when any socket is ready. WSAPoll differs
    // from poll(2) for a socket that is not open: alone, it fails the whole
    // call with WSAENOTSOCK, and next to open sockets it reports POLLNVAL
    // without counting it or ending the wait. A check without waiting comes
    // first, so such a socket makes the wait ready at once, as POLLNVAL does
    // after poll(2).
    bool poll_sockets(int timeout_ms) {
        if (poll_sockets_once(0) || timeout_ms == 0) return any_socket_ready();
        return poll_sockets_once(timeout_ms);
    }

    // One WSAPoll. Readiness is any reported event, POLLNVAL included, not
    // WSAPoll's count, which leaves POLLNVAL out.
    bool poll_sockets_once(int timeout_ms) {
        for (auto& entry : sockets_) entry.revents = 0;
        const int count = ::WSAPoll(sockets_.data(), static_cast<ULONG>(sockets_.size()), timeout_ms);
        if (count == SOCKET_ERROR) {
            const int error = ::WSAGetLastError();
            for (auto& entry : sockets_) entry.revents = 0;
            if (error == WSAENOTSOCK) {
                find_invalid_sockets();
            } else if (error != WSAEINTR) {
                throw std::system_error(error, std::system_category(), "WSAPoll failed while waiting for host requests");
            }
        }
        for (std::size_t index = 0; index < sockets_.size(); ++index) socket_ready_[index] = sockets_[index].revents;
        return any_socket_ready();
    }

    // After WSAENOTSOCK: polls each socket alone, without waiting, to mark
    // the ones that are not open with POLLNVAL and report the others.
    void find_invalid_sockets() {
        for (auto& entry : sockets_) {
            WSAPOLLFD alone{entry.fd, entry.events, 0};
            if (::WSAPoll(&alone, 1, 0) != SOCKET_ERROR) {
                entry.revents = alone.revents;
                continue;
            }
            const int error = ::WSAGetLastError();
            if (error == WSAENOTSOCK) {
                entry.revents = POLLNVAL;
            } else if (error != WSAEINTR) {
                throw std::system_error(error, std::system_category(), "WSAPoll failed while waiting for host requests");
            }
        }
    }

    bool any_socket_ready() const {
        for (const short events : socket_ready_) {
            if (events != 0) return true;
        }
        return false;
    }

    // Waits for any handle, then sees which handles are signaled.
    bool wait_handles(int timeout_ms) {
        if (timeout_ms != 0) {
            const auto max_handles = static_cast<std::size_t>(MAXIMUM_WAIT_OBJECTS);
            const DWORD timeout = timeout_ms < 0 ? INFINITE : static_cast<DWORD>(timeout_ms);
            DWORD result = WAIT_FAILED;
            if (handles_.size() <= max_handles) {
                const auto count = static_cast<DWORD>(handles_.size());
                result = ::WaitForMultipleObjects(count, handles_.data(), FALSE, timeout);
                check_wait_result(result, count);
            } else {
                result = wait_fanned_in(timeout);
            }
            if (result == WAIT_TIMEOUT) return false;
        }
        bool any = false;
        for (std::size_t index = 0; index < handles_.size(); ++index) {
            const DWORD result = ::WaitForSingleObject(handles_[index], 0);
            check_wait_result(result, 1);
            handle_ready_[index] = result == WAIT_OBJECT_0;
            any = any || handle_ready_[index];
        }
        return any;
    }

    // WaitForMultipleObjects takes at most MAXIMUM_WAIT_OBJECTS handles: the
    // first ones minus one are waited for directly, and the rest through
    // thread-pool waits that signal one event, the last handle of the set.
    DWORD wait_fanned_in(DWORD timeout) {
        const std::size_t direct = MAXIMUM_WAIT_OBJECTS - 1;
        const HANDLE event = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (event == nullptr) {
            throw std::system_error(static_cast<int>(::GetLastError()), std::system_category(),
                                    "creating the event for host handles");
        }
        std::vector<HANDLE> registered;
        registered.reserve(handles_.size() - direct);
        const auto unregister = [&] {
            // Waits for running callbacks, so none touches the event after
            // it is closed.
            for (const HANDLE wait : registered) ::UnregisterWaitEx(wait, INVALID_HANDLE_VALUE);
            ::CloseHandle(event);
        };
        for (std::size_t index = direct; index < handles_.size(); ++index) {
            HANDLE wait = nullptr;
            if (!::RegisterWaitForSingleObject(&wait, handles_[index], wake_fan_in, event, INFINITE,
                                               WT_EXECUTEONLYONCE | WT_EXECUTEINWAITTHREAD)) {
                const auto error = static_cast<int>(::GetLastError());
                unregister();
                throw std::system_error(error, std::system_category(), "waiting for host handles");
            }
            registered.push_back(wait);
        }
        std::vector<HANDLE> set(handles_.begin(), handles_.begin() + static_cast<std::ptrdiff_t>(direct));
        set.push_back(event);
        const auto count = static_cast<DWORD>(set.size());
        const DWORD result = ::WaitForMultipleObjects(count, set.data(), FALSE, timeout);
        const auto error = static_cast<int>(::GetLastError());
        unregister();
        if (result == WAIT_FAILED) throw std::system_error(error, std::system_category(), "waiting for host handles");
        check_wait_result(result, count);
        return result;
    }

    std::vector<Slot> slots_;
    std::map<SOCKET, std::size_t> socket_slots_;
    std::vector<WSAPOLLFD> sockets_;
    std::vector<short> socket_ready_;
    std::map<HANDLE, std::size_t> handle_slots_;
    std::vector<HANDLE> handles_;
    std::vector<bool> handle_ready_;
};

#else

short poll_events(PosixWait::Events events) {
    switch (events) {
    case PosixWait::Events::Read: return POLLIN;
    case PosixWait::Events::Write: return POLLOUT;
    case PosixWait::Events::ReadWrite: return POLLIN | POLLOUT;
    }
    throw std::logic_error("invalid POSIX wait events");
}

struct DescriptorSlot {
    std::size_t index;
    const PosixWait* provider;
};

#ifdef __linux__
// NativeWaits coalesces interests and applies results in request order. Keep
// one level-triggered set per driver thread, not per suspended operation.
class EpollSet {
public:
    EpollSet() = default;
    ~EpollSet() {
        if (descriptor_ >= 0) ::close(descriptor_);
    }
    EpollSet(const EpollSet&) = delete;
    EpollSet& operator=(const EpollSet&) = delete;

    bool wait(std::vector<pollfd>& entries, const std::map<int, DescriptorSlot>& wanted, int timeout_ms) {
        // Bound retained per-thread storage. Larger checks use poll over the
        // full set, never a prefix which could change delivery order.
        if (entries.size() > 4096) return discard();
        if (descriptor_ < 0) descriptor_ = ::epoll_create1(EPOLL_CLOEXEC);
        if (descriptor_ < 0) return false;
        for (auto at = registered_.begin(); at != registered_.end();) {
            if (wanted.contains(at->first)) {
                ++at;
                continue;
            }
            // A dup may keep the old file registered after close. If we can
            // no longer address it, retire the set rather than spin on it.
            if (::epoll_ctl(descriptor_, EPOLL_CTL_DEL, at->first, nullptr) < 0) return discard();
            at = registered_.erase(at);
        }
        for (const auto& [fd, slot] : wanted) {
            auto& entry = entries[slot.index];
            entry.revents = 0;
            const auto [at, inserted] = registered_.try_emplace(fd);
            auto& registration = at->second;
            registration.index = slot.index;
            const auto* lease = slot.provider ? &slot.provider->descriptor_lease : nullptr;
            if (!inserted && registration.events == entry.events && lease && !lease->expired() &&
                !lease->owner_before(registration.lease) && !registration.lease.owner_before(*lease)) continue;

            // An unleased source may replace the file without changing the
            // descriptor. MOD validates the kernel binding. ENOENT, EPERM
            // (regular file) and partial updates all take the safe fallback.
            if (generation_ == UINT32_MAX) return discard();
            epoll_event event{};
            event.events = (entry.events & POLLIN ? EPOLLIN : 0u) | (entry.events & POLLOUT ? EPOLLOUT : 0u);
            event.data.u64 = (++generation_ << 32) | static_cast<std::uint32_t>(fd);
            if (::epoll_ctl(descriptor_, inserted ? EPOLL_CTL_ADD : EPOLL_CTL_MOD, fd, &event) < 0) return discard();
            registration.token = event.data.u64;
            registration.events = entry.events;
            registration.lease = lease ? *lease : std::weak_ptr<const void>{};
        }

        events_.resize(entries.size());
        const int count = ::epoll_wait(descriptor_, events_.data(), static_cast<int>(events_.size()), timeout_ms);
        if (count < 0) {
            if (errno != EINTR) throw std::runtime_error("epoll_wait failed while waiting for host requests");
            return true;
        }
        for (int i = 0; i < count; ++i) {
            const auto token = events_[i].data.u64;
            const auto at = registered_.find(static_cast<int>(static_cast<std::uint32_t>(token)));
            if (at == registered_.end() || at->second.token != token) continue;
            const auto got = events_[i].events;
            auto& entry = entries[at->second.index];
            entry.revents |= static_cast<short>((got & EPOLLIN ? POLLIN : 0) | (got & EPOLLOUT ? POLLOUT : 0) |
                                                (got & EPOLLERR ? POLLERR : 0) | (got & EPOLLHUP ? POLLHUP : 0));
        }
        return true;
    }

private:
    bool discard() {
        if (descriptor_ >= 0) ::close(descriptor_);
        descriptor_ = -1;
        registered_.clear();
        generation_ = 0; // No token survives closing its epoll instance.
        return false;
    }

    struct Registration {
        std::uint64_t token = 0;
        std::size_t index = 0;
        short events = 0;
        std::weak_ptr<const void> lease;
    };
    int descriptor_ = -1;
    std::uint64_t generation_ = 0;
    std::map<int, Registration> registered_;
    std::vector<epoll_event> events_;
};
#endif

#ifdef __linux__
// The io_uring backend: one ring per driver thread. Each check submits a
// one-shot IORING_OP_POLL_ADD per descriptor and, for a bounded wait, an
// IORING_OP_TIMEOUT; waits for the first completion; then removes the polls
// and the timeout that did not complete and reaps every completion, so the
// ring is empty again before the check returns. Raw system calls: no
// liburing. Readiness is reported as poll(2) would report it.
class UringSet {
public:
    UringSet() {
        io_uring_params parameters{};
        descriptor_ = static_cast<int>(::syscall(__NR_io_uring_setup, entries, &parameters));
        if (descriptor_ < 0) return;
        const auto sq_bytes = parameters.sq_off.array + parameters.sq_entries * sizeof(std::uint32_t);
        const auto cq_bytes = parameters.cq_off.cqes + parameters.cq_entries * sizeof(io_uring_cqe);
        const bool single = (parameters.features & IORING_FEAT_SINGLE_MMAP) != 0;
        sq_bytes_ = single ? std::max(sq_bytes, cq_bytes) : sq_bytes;
        cq_bytes_ = single ? 0 : cq_bytes;
        sq_ring_ = ::mmap(nullptr, sq_bytes_, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, descriptor_,
                          IORING_OFF_SQ_RING);
        if (sq_ring_ == MAP_FAILED) {
            close_all();
            return;
        }
        cq_ring_ = single ? sq_ring_
                          : ::mmap(nullptr, cq_bytes_, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE,
                                   descriptor_, IORING_OFF_CQ_RING);
        if (cq_ring_ == MAP_FAILED) {
            close_all();
            return;
        }
        sqes_bytes_ = parameters.sq_entries * sizeof(io_uring_sqe);
        sqes_ = static_cast<io_uring_sqe*>(::mmap(nullptr, sqes_bytes_, PROT_READ | PROT_WRITE,
                                                  MAP_SHARED | MAP_POPULATE, descriptor_, IORING_OFF_SQES));
        if (sqes_ == MAP_FAILED) {
            close_all();
            return;
        }
        auto* sq = static_cast<char*>(sq_ring_);
        sq_head_ = reinterpret_cast<unsigned*>(sq + parameters.sq_off.head);
        sq_tail_ = reinterpret_cast<unsigned*>(sq + parameters.sq_off.tail);
        sq_mask_ = *reinterpret_cast<unsigned*>(sq + parameters.sq_off.ring_mask);
        sq_array_ = reinterpret_cast<unsigned*>(sq + parameters.sq_off.array);
        sq_entries_ = parameters.sq_entries;
        auto* cq = static_cast<char*>(cq_ring_);
        cq_head_ = reinterpret_cast<unsigned*>(cq + parameters.cq_off.head);
        cq_tail_ = reinterpret_cast<unsigned*>(cq + parameters.cq_off.tail);
        cq_mask_ = *reinterpret_cast<unsigned*>(cq + parameters.cq_off.ring_mask);
        cqes_ = reinterpret_cast<io_uring_cqe*>(cq + parameters.cq_off.cqes);
        usable_ = true;
    }
    ~UringSet() { close_all(); }
    UringSet(const UringSet&) = delete;
    UringSet& operator=(const UringSet&) = delete;
    bool usable() const { return usable_; }

    // Fills `revents`; false when the ring cannot take this many polls, and
    // poll(2) must serve the check.
    bool wait(std::vector<pollfd>& entries, int timeout_ms) {
        // Polls, a timeout, then as many removals: within one submission.
        if (2 * entries.size() + 2 > sq_entries_) return false;
        for (auto& entry : entries) entry.revents = 0;
        std::vector<bool> done(entries.size(), false);
        std::size_t outstanding = 0;
        for (std::size_t i = 0; i < entries.size(); ++i) {
            if (entries[i].fd < 0) {
                done[i] = true;
                continue;
            }
            auto& sqe = next_sqe();
            sqe.opcode = IORING_OP_POLL_ADD;
            sqe.fd = entries[i].fd;
            sqe.poll32_events = static_cast<std::uint32_t>(entries[i].events);
            sqe.user_data = i + 1;
            ++outstanding;
        }
        __kernel_timespec span{};
        bool timer = false;
        if (timeout_ms >= 0) {
            span.tv_sec = timeout_ms / 1000;
            span.tv_nsec = static_cast<long long>(timeout_ms % 1000) * 1'000'000;
            auto& sqe = next_sqe();
            sqe.opcode = IORING_OP_TIMEOUT;
            sqe.fd = -1;
            sqe.addr = reinterpret_cast<std::uint64_t>(&span);
            sqe.len = 1;
            sqe.user_data = timeout_tag;
            timer = true;
            ++outstanding;
        }
        if (outstanding == 0) return true;
        bool ready = false;
        bool timer_done = !timer;
        const auto reap = [&] {
            unsigned head = *cq_head_;
            const unsigned tail = __atomic_load_n(cq_tail_, __ATOMIC_ACQUIRE);
            for (; head != tail; ++head) {
                const auto& cqe = cqes_[head & cq_mask_];
                if (cqe.user_data == timeout_tag) {
                    timer_done = true;
                    --outstanding;
                } else if (cqe.user_data >= 1 && cqe.user_data <= entries.size()) {
                    const auto index = static_cast<std::size_t>(cqe.user_data - 1);
                    if (!done[index]) {
                        done[index] = true;
                        --outstanding;
                        if (cqe.res > 0) {
                            entries[index].revents = static_cast<short>(cqe.res);
                            ready = true;
                        } else if (cqe.res != -ECANCELED) {
                            entries[index].revents = POLLERR;
                            ready = true;
                        }
                    }
                }
                // Removal completions carry remove_tag and are not counted.
            }
            __atomic_store_n(cq_head_, head, __ATOMIC_RELEASE);
        };
        if (!enter(pending_submissions_, 1)) return false;
        reap();
        while (!ready && !timer_done) {
            if (!enter(0, 1)) return false;
            reap();
        }
        // Remove what did not complete, then reap until nothing is left.
        for (std::size_t i = 0; i < entries.size(); ++i) {
            if (done[i]) continue;
            auto& sqe = next_sqe();
            sqe.opcode = IORING_OP_POLL_REMOVE;
            sqe.fd = -1;
            sqe.addr = i + 1;
            sqe.user_data = remove_tag;
        }
        if (!timer_done) {
            auto& sqe = next_sqe();
            sqe.opcode = IORING_OP_TIMEOUT_REMOVE;
            sqe.fd = -1;
            sqe.addr = timeout_tag;
            sqe.user_data = remove_tag;
        }
        if (pending_submissions_ != 0 && !enter(pending_submissions_, 0)) return false;
        while (outstanding != 0) {
            if (!enter(0, 1)) return false;
            reap();
        }
        // The removals' own completions.
        reap();
        return true;
    }

private:
    static constexpr unsigned entries = 256;
    static constexpr std::uint64_t timeout_tag = ~std::uint64_t{0};
    static constexpr std::uint64_t remove_tag = ~std::uint64_t{0} - 1;

    io_uring_sqe& next_sqe() {
        const unsigned tail = *sq_tail_;
        const unsigned index = tail & sq_mask_;
        auto& sqe = sqes_[index];
        std::memset(&sqe, 0, sizeof sqe);
        sq_array_[index] = index;
        __atomic_store_n(sq_tail_, tail + 1, __ATOMIC_RELEASE);
        ++pending_submissions_;
        return sqe;
    }

    bool enter(unsigned submit, unsigned wait) {
        for (;;) {
            const long result = ::syscall(__NR_io_uring_enter, descriptor_, submit, wait,
                                          wait != 0 ? IORING_ENTER_GETEVENTS : 0, nullptr, 0);
            if (result >= 0) {
                pending_submissions_ -= std::min<unsigned>(pending_submissions_, static_cast<unsigned>(result));
                submit -= std::min<unsigned>(submit, static_cast<unsigned>(result));
                if (submit == 0) return true;
                wait = 0;
                continue;
            }
            if (errno == EINTR) {
                if (submit == 0) return true; // The caller checks the ring again.
                continue;
            }
            usable_ = false;
            return false;
        }
    }

    void close_all() {
        if (sqes_ && sqes_ != MAP_FAILED) ::munmap(sqes_, sqes_bytes_);
        if (cq_ring_ && cq_ring_ != MAP_FAILED && cq_ring_ != sq_ring_) ::munmap(cq_ring_, cq_bytes_);
        if (sq_ring_ && sq_ring_ != MAP_FAILED) ::munmap(sq_ring_, sq_bytes_);
        if (descriptor_ >= 0) ::close(descriptor_);
        sqes_ = nullptr;
        cq_ring_ = sq_ring_ = nullptr;
        descriptor_ = -1;
        usable_ = false;
    }

    int descriptor_ = -1;
    bool usable_ = false;
    void* sq_ring_ = nullptr;
    void* cq_ring_ = nullptr;
    io_uring_sqe* sqes_ = nullptr;
    std::size_t sq_bytes_ = 0;
    std::size_t cq_bytes_ = 0;
    std::size_t sqes_bytes_ = 0;
    unsigned* sq_head_ = nullptr;
    unsigned* sq_tail_ = nullptr;
    unsigned* sq_array_ = nullptr;
    unsigned sq_mask_ = 0;
    unsigned sq_entries_ = 0;
    unsigned* cq_head_ = nullptr;
    unsigned* cq_tail_ = nullptr;
    unsigned cq_mask_ = 0;
    io_uring_cqe* cqes_ = nullptr;
    unsigned pending_submissions_ = 0;
};
#endif

#ifdef NEURA_HAS_KQUEUE
// Register only this wait's descriptors. Readiness (including EOF) still
// goes to the caller in its original order, including duplicate interests.
bool wait_kqueue(std::vector<pollfd>& descriptors, int timeout_ms) {
    const int queue = ::kqueue();
    if (queue < 0) return false;
    ::fcntl(queue, F_SETFD, FD_CLOEXEC);
    std::vector<struct kevent> interests;
    for (const auto& item : descriptors) {
        struct kevent event;
        if ((item.events & POLLIN) != 0) {
            EV_SET(&event, item.fd, EVFILT_READ, EV_ADD, 0, 0, nullptr);
            interests.push_back(event);
        }
        if ((item.events & POLLOUT) != 0) {
            EV_SET(&event, item.fd, EVFILT_WRITE, EV_ADD, 0, 0, nullptr);
            interests.push_back(event);
        }
    }
    if (interests.empty()) {
        ::close(queue);
        return false;
    }
    std::vector<struct kevent> ready(interests.size());
    timespec timeout{timeout_ms / 1000, (timeout_ms % 1000) * 1'000'000L};
    const int found = ::kevent(queue, interests.data(), static_cast<int>(interests.size()), ready.data(),
                               static_cast<int>(ready.size()), timeout_ms < 0 ? nullptr : &timeout);
    ::close(queue);
    if (found < 0) return false;
    for (int index = 0; index < found; ++index) {
        if ((ready[index].flags & EV_ERROR) != 0) return false;
    }
    for (int index = 0; index < found; ++index) {
        auto& event = ready[index];
        const short flag = event.filter == EVFILT_WRITE ? POLLOUT : POLLIN;
        for (auto& item : descriptors) {
            if (static_cast<std::uintptr_t>(item.fd) == event.ident && (item.events & flag) != 0) {
                item.revents |= flag;
            }
        }
    }
    return true;
}
#endif

// One poll entry per descriptor: interests on the same descriptor (two
// operations, or an operation and background work on its socket) share it.
// poll(2) on macOS reports readiness on only one of several entries for the
// same descriptor, so duplicates would leave the others never ready.
class NativeWaits {
public:
    std::size_t add(PosixWait::Interest source, const PosixWait* provider = nullptr) {
        const int fd = static_cast<int>(source.descriptor);
        const short events = poll_events(source.events);
        auto found = entry_of_.find(fd);
        if (found == entry_of_.end()) {
            const DescriptorSlot slot{descriptors_.size(), provider};
            if (spare_.empty()) {
                found = entry_of_.emplace(fd, slot).first;
            } else {
                auto node = std::move(spare_.back());
                spare_.pop_back();
                node.key() = fd;
                node.mapped() = slot;
                found = entry_of_.insert(std::move(node)).position;
            }
            descriptors_.push_back({fd, 0, 0});
        } else {
            // Mixed ownership: validate the binding at each check.
            found->second.provider = nullptr;
        }
        descriptors_[found->second.index].events |= events;
        const auto slot = slots_.size();
        slots_.push_back({found->second.index, events});
        return slot;
    }

    std::size_t add(WindowsWait) {
        throw std::logic_error("a Windows handle wait needs Win32");
    }

    // Forgets every interest and keeps the storage for the next check.
    void clear() {
        while (!entry_of_.empty()) spare_.push_back(entry_of_.extract(entry_of_.begin()));
        descriptors_.clear();
        slots_.clear();
    }

    // Not inlined: see wait_without_thread.
    [[gnu::noinline]] void wait(int timeout_ms, [[maybe_unused]] IoBackend backend) {
        if (descriptors_.empty()) return;
#ifdef __linux__
        // A set pays when descriptors stay in it between checks. One without a
        // lease is entered again at each check, and one that was closed
        // meanwhile ends the whole set.
        const bool few_unleased = descriptors_.size() <= 64 && std::ranges::any_of(entry_of_, [](const auto& entry) {
            return !entry.second.provider || entry.second.provider->descriptor_lease.expired();
        });
        if (backend == IoBackend::Epoll && !few_unleased) {
            thread_local EpollSet set;
            if (set.wait(descriptors_, entry_of_, timeout_ms)) return;
        } else if (backend == IoBackend::IoUring) {
            thread_local UringSet ring;
            if (ring.usable() && ring.wait(descriptors_, timeout_ms)) return;
        }
#endif
#ifdef NEURA_HAS_KQUEUE
        if (backend == IoBackend::Kqueue && wait_kqueue(descriptors_, timeout_ms)) return;
#endif
        const int count = ::poll(descriptors_.data(), static_cast<nfds_t>(descriptors_.size()), timeout_ms);
        if (count < 0) {
            if (errno != EINTR) throw std::runtime_error("poll failed while waiting for host requests");
            for (auto& descriptor : descriptors_) descriptor.revents = 0;
        }
    }

    // Ready for what this interest asked, or failed (which wakes every
    // interest on the descriptor, as a separate entry would have been).
    bool ready(std::size_t slot) const {
        const auto& [entry, events] = slots_[slot];
        return (descriptors_[entry].revents & (events | POLLERR | POLLHUP | POLLNVAL)) != 0;
    }

private:
    struct Slot {
        std::size_t entry;
        short events;
    };
    std::vector<pollfd> descriptors_;
    std::map<int, DescriptorSlot> entry_of_;
    std::vector<std::map<int, DescriptorSlot>::node_type> spare_; // The nodes of earlier checks.
    std::vector<Slot> slots_;
};

#endif

} // namespace

// What one check of the sources collects. The queue of a run keeps it, emptied,
// for the run's next check; it goes with the queue, so no other run sees it.
struct PendingRequests::SourceCheck {
    struct Check {
        Entry* entry;
        std::optional<std::size_t> native_index{};
        ExternalSignal* external = nullptr;
        bool ready = false;
    };
    NativeWaits native;
    std::vector<Check> checks;
};

#ifdef __linux__
// Per execution, never shared across two runs on the same native thread.
// Narrow fast path: an immutable wait backed by a real descriptor owner.
// Dynamic provider interests, phased/external signals, background wakes,
// duplicate registrations, and unsupported descriptors take the full check.
struct PendingRequests::PersistentLinuxWait {
    static constexpr std::size_t maximum = 4096;
    struct Watch {
        int fd;
        std::uint64_t token;
        std::shared_ptr<const void> owner;
        std::int64_t deadline;
    };
    struct Candidate { std::uint64_t sequence; bool ready; };

    int fd = -1;
    std::uint64_t last_token = 0;
    std::map<std::uint64_t, Watch> watches;
    std::map<std::uint64_t, std::uint64_t> token_to_sequence;
    std::set<int> descriptors;
    std::set<std::pair<std::int64_t, std::uint64_t>> deadlines;
    std::set<std::uint64_t> timed_sequences;
    std::set<std::uint64_t> answers;
    std::vector<epoll_event> events;
    std::vector<Candidate> candidates;

    ~PersistentLinuxWait() {
        if (fd >= 0) ::close(fd);
    }

    // Whether the set can hold a request of this form. One that cannot be held
    // rules the set out for the whole queue.
    static bool admits(const Entry& entry) {
        if (entry.answer) return true;
        const auto& op = entry.operation;
        const auto* posix = std::get_if<PosixWait>(&op.wait_source);
        return !entry.reactor_generation && posix && !posix->current_interest && !op.wake_at && !op.attempt_phase &&
               posix->interest.descriptor >= 0 && posix->interest.descriptor <= INT_MAX;
    }

    bool insert(std::uint64_t sequence, const Entry& entry) {
        if (entry.answer) {
            answers.insert(sequence);
            return true;
        }
        if (!admits(entry) || watches.size() == maximum || last_token == UINT64_MAX) return false;
        const auto& op = entry.operation;
        const auto* posix = std::get_if<PosixWait>(&op.wait_source);
        auto owner = posix->descriptor_lease.lock();
        if (!owner) return false;
        const auto socket = static_cast<int>(posix->interest.descriptor);
        if (descriptors.contains(socket)) return false;
        // Queues of immediate answers, timers or external signals never
        // need a kernel set. Open it only for the first eligible watch.
        if (fd < 0) {
            fd = ::epoll_create1(EPOLL_CLOEXEC);
            if (fd < 0) return false;
        }
        epoll_event event{};
        const auto mask = poll_events(posix->interest.events);
        event.events = (mask & POLLIN ? EPOLLIN : 0u) | (mask & POLLOUT ? EPOLLOUT : 0u);
        event.data.u64 = ++last_token;
        // All owning allocations precede the kernel operation. If any
        // registration cannot be installed, the caller drops the entire set
        // before falling back; a partial kernel snapshot is never delivered.
        if (events.size() < watches.size() + 1)
            events.resize(std::min(maximum, std::max<std::size_t>(8, events.size() * 2)));
        watches.emplace(sequence, Watch{socket, last_token, std::move(owner), op.deadline});
        token_to_sequence.emplace(last_token, sequence);
        descriptors.insert(socket);
        if (op.deadline != none) {
            deadlines.emplace(op.deadline, sequence);
            timed_sequences.insert(sequence);
        }
        int result;
        do { result = ::epoll_ctl(fd, EPOLL_CTL_ADD, socket, &event); } while (result < 0 && errno == EINTR);
        return result == 0;
    }

    bool retire(std::uint64_t sequence) noexcept {
        const auto at = watches.find(sequence);
        if (at == watches.end()) return true;
        const auto& watch = at->second;
        int result;
        do { result = ::epoll_ctl(fd, EPOLL_CTL_DEL, watch.fd, nullptr); } while (result < 0 && errno == EINTR);
        if (result != 0) return false;
        token_to_sequence.erase(watch.token);
        descriptors.erase(watch.fd);
        if (watch.deadline != none) {
            deadlines.erase({watch.deadline, sequence});
            timed_sequences.erase(sequence);
        }
        watches.erase(at); // Release the descriptor owner only after DEL.
        return true;
    }

    void wait_ready(int timeout_ms) {
        candidates.clear();
        if (watches.empty()) return;
        // This buffer can hold all registrations: one level-triggered
        // snapshot, not a readiness prefix that could change delivery order.
        const auto ready = ::epoll_wait(fd, events.data(), static_cast<int>(events.size()), timeout_ms);
        if (ready < 0 && errno != EINTR)
            throw std::runtime_error("epoll_wait failed while waiting for host requests");
        for (int index = 0; index < ready; ++index) {
            const auto& event = events[index];
            if ((event.events & (EPOLLIN | EPOLLOUT | EPOLLERR | EPOLLHUP)) == 0) continue;
            // epoll_event can be packed. Give find an aligned key to bind to.
            const auto token = event.data.u64;
            if (const auto found = token_to_sequence.find(token); found != token_to_sequence.end())
                candidates.push_back({found->second, true});
        }
        sort_from(candidates.begin());
    }

    void sort_from(std::vector<Candidate>::iterator first) {
        std::sort(first, candidates.end(), [](const Candidate& a, const Candidate& b) {
            if (a.sequence != b.sequence) return a.sequence < b.sequence;
            return a.ready && !b.ready;
        });
    }
};
#endif

PendingRequests::PendingRequests(TaskClock& clock, IoBackend backend) : clock_(clock), backend_(backend) {}
PendingRequests::~PendingRequests() = default;

IoBackend io_backend() {
#ifdef _WIN32
    return IoBackend::WaitForMultipleObjects;
#elif defined(__linux__)
    // Kept: a server makes a queue for every request.
    static const IoBackend selected = [] {
        require_bound_environment("NEURA_IO_BACKEND");
        const char* text = std::getenv("NEURA_IO_BACKEND");
        if (!text || !*text || std::string_view(text) == "epoll") return IoBackend::Epoll;
        return std::string_view(text) == "io_uring" ? IoBackend::IoUring : IoBackend::Poll;
    }();
    return selected;
#else
    return IoBackend::Poll;
#endif
}

void PendingRequests::apply_service_selection(const HostRequest& request, const HostSignature& signature,
                                              const HostCompletion& completion) {
    if (!completion.success || signature.name != "neura.runtime.event_loop" || signature.version != 1) return;
    switch (request.arguments.at(0).bits) {
    case 1: backend_ = IoBackend::IoUring; break;
    case 2: backend_ = IoBackend::Epoll; break;
    case 3: backend_ = IoBackend::Kqueue; break;
    case 4:
#ifdef _WIN32
        backend_ = IoBackend::WaitForMultipleObjects;
#else
        backend_ = IoBackend::Poll;
#endif
        break;
    }
#ifdef __linux__
    if (backend_ != IoBackend::Epoll) {
        persistent_.reset();
        persistent_retry_ = true;
    }
#endif
}

const char* io_backend_name(IoBackend backend) {
    switch (backend) {
    case IoBackend::Poll: return "poll";
    case IoBackend::Epoll: return "epoll";
    case IoBackend::IoUring: return "io_uring";
    case IoBackend::Kqueue: return "kqueue";
    // WSAPoll for sockets and WaitForMultipleObjects for handles (W14).
    case IoBackend::WaitForMultipleObjects: return "wsapoll+waitformultipleobjects";
    }
    return "poll";
}

namespace {

void validate_wait_source(const WaitSource& source) {
    if (const auto* external = std::get_if<ExternalWait>(&source); external && !external->signal)
        throw std::logic_error("an external wait needs a signal token");
    if (const auto* windows = std::get_if<WindowsWait>(&source); windows && !windows->handle)
        throw std::logic_error("a Windows wait needs a handle");
}

std::optional<HostCompletion> attempt_pending(PendingOperation& op, bool cancelled, bool no_new_phase = false) {
    if (!op.attempt_phase) return op.attempt(cancelled);
    auto result = op.attempt_phase(op.wait_source, cancelled, no_new_phase);
    if (!result && !cancelled) validate_wait_source(op.wait_source);
    return result;
}

} // namespace

void PendingRequests::add(std::uint64_t sequence, std::variant<HostCompletion, PendingOperation> started,
                          bool cancellable) {
    Entry entry;
    entry.cancellable = cancellable;
    if (auto* completion = std::get_if<HostCompletion>(&started)) {
        // A completion inside begin() is still delivered at a scheduling point.
        entry.answer = std::move(*completion);
    } else {
        entry.operation = std::move(std::get<PendingOperation>(started));
        if (static_cast<bool>(entry.operation.attempt) == static_cast<bool>(entry.operation.attempt_phase)) {
            throw std::logic_error("a pending host operation must supply one attempt function");
        }
        if (entry.operation.deadline != none && !entry.operation.expire) {
            throw std::logic_error("a pending host operation with a deadline has no expire function");
        }
        validate_wait_source(entry.operation.wait_source);
    }
    const auto [at, inserted] = entries_.emplace(sequence, std::move(entry));
    if (!inserted) {
        throw std::logic_error("host request " + std::to_string(sequence) + " started twice");
    }
#ifdef __linux__
    if (persistent_) {
        try {
            if (persistent_->insert(sequence, at->second)) return;
        } catch (...) {
            // Canonical entries retain ownership; never keep partial state.
            persistent_.reset();
            throw;
        }
        persistent_.reset();
        persistent_retry_ = false;
    } else {
        persistent_retry_ = true;
    }
#endif
}

void PendingRequests::add_background(BackgroundWork* work) {
    if (work && std::find(background_.begin(), background_.end(), work) == background_.end()) {
        background_.push_back(work);
#ifdef __linux__
        persistent_.reset();
#endif
    }
}

bool PendingRequests::background_live() const {
    return std::any_of(background_.begin(), background_.end(), [](const BackgroundWork* work) { return work->live(); });
}

void PendingRequests::service() {
    if (background_.empty()) return;
    const auto now = clock_.now();
    const auto real = std::chrono::steady_clock::now();
    const bool floor_passed = real >= service_floor_;
    bool ran = false;
    for (auto* work : background_) {
        if (!work->live()) continue;
        if (floor_passed || work->wake_at(now) <= now) {
            work->run();
            ran = true;
        }
    }
    if (ran && floor_passed) service_floor_ = real + service_floor;
}

void PendingRequests::cancel(std::uint64_t sequence) {
    const auto found = entries_.find(sequence);
    if (found == entries_.end()) return;
    auto& entry = found->second;
    entry.cancelled = true;
    // A finished operation keeps its answer. A noncancellable one runs to its end.
    if (entry.answer || !entry.cancellable) return;
    check(0, sequence);
    if (!entry.answer) {
        auto answer = attempt_pending(entry.operation, true);
        entry.answer = answer ? std::move(*answer) : HostCompletion::failed(HostValue{host_error::cancelled, {}, {}});
    }
#ifdef __linux__
    update_persistent_linux(sequence, entry);
#endif
}

#ifdef __linux__
void PendingRequests::use_stepped_wait_owner() noexcept {
    persistent_.reset();
    persistent_allowed_ = false;
}

void PendingRequests::update_persistent_linux(std::uint64_t sequence, Entry& entry) {
    if (!persistent_ || !entry.answer) return;
    try {
        persistent_->answers.insert(sequence);
    } catch (...) {
        persistent_.reset();
        throw;
    }
    if (!persistent_->retire(sequence)) {
        persistent_.reset();
        persistent_retry_ = false;
    }
}

void PendingRequests::erase_persistent_linux(std::uint64_t sequence) noexcept {
    if (persistent_) {
        persistent_->answers.erase(sequence);
        if (!persistent_->retire(sequence)) persistent_.reset();
    }
    persistent_retry_ = true;
}

bool PendingRequests::check_persistent_linux(int timeout_ms) {
    if (!persistent_allowed_ || backend_ != IoBackend::Epoll || !background_.empty()) return false;
    if (!persistent_) {
        if (!persistent_retry_ || entries_.empty()) return false;
        persistent_retry_ = false;
        for (const auto& [sequence, entry] : entries_)
            if (!PersistentLinuxWait::admits(entry)) return false;
        auto trial = std::make_unique<PersistentLinuxWait>();
        for (const auto& [sequence, entry] : entries_)
            if (!trial->insert(sequence, entry)) return false;
        persistent_ = std::move(trial);
    }

    auto& wait = *persistent_;
    wait.wait_ready(timeout_ms);
    auto& candidates = wait.candidates;
    // Reference checks sample the clock just before the first unanswered
    // timed sequence, even if that fd isn't ready. Earlier ready callbacks
    // may themselves advance the clock, so do not move this read forward.
    std::optional<std::int64_t> now;
    std::size_t processed = 0;
    const auto timed_first = wait.timed_sequences.empty() ? std::optional<std::uint64_t>{} :
                                                             *wait.timed_sequences.begin();
    if (timed_first) {
        while (processed < candidates.size() && candidates[processed].sequence < *timed_first) {
            const auto candidate = candidates[processed++];
            auto& entry = entries_.at(candidate.sequence);
            advance_ready(entry, true, now, false);
        }
        if (!now) now = clock_.now();
        for (auto at = wait.deadlines.begin(); at != wait.deadlines.end() && at->first <= *now; ++at)
            candidates.push_back({at->second, false});
        wait.sort_from(candidates.begin() + static_cast<std::ptrdiff_t>(processed));
    }
    for (auto index = processed; index < candidates.size();) {
        bool ready = false;
        const auto sequence = candidates[index].sequence;
        do { ready |= candidates[index++].ready; }
        while (index < candidates.size() && candidates[index].sequence == sequence);
        advance_ready(entries_.at(sequence), ready, now, false);
    }

    // Retire only after every provider callback for this readiness cut.
    for (const auto candidate : candidates) {
        update_persistent_linux(candidate.sequence, entries_.at(candidate.sequence));
        // A DEL failure discards the set, including candidates. Do not run
        // a second native/provider check for this scheduling point.
        if (!persistent_) break;
    }
    return true;
}
#endif

void PendingRequests::check(int timeout_ms, std::optional<std::uint64_t> only) {
#ifdef __linux__
    if (!only) {
        try {
            if (check_persistent_linux(timeout_ms)) return;
        } catch (...) {
            // The provider may have completed earlier sequences before
            // throwing. A later check must not retry those operations.
            persistent_.reset();
            throw;
        }
    }
#endif
    // Probing one cancellation must not rewrite a full epoll set. A
    // level-triggered poll on one descriptor has the same ready/failure mask.
    check_sources(timeout_ms, only, only && backend_ == IoBackend::Epoll ? IoBackend::Poll : backend_);
}

void PendingRequests::check_sources(int timeout_ms, std::optional<std::uint64_t> only, IoBackend backend) {
    // Taken for the time of the check: one that ends in an exception leaves
    // nothing behind.
    auto buffers = source_check_ ? std::move(source_check_) : std::make_unique<SourceCheck>();
    auto& [native, checks] = *buffers;
    const auto add_check = [&](Entry& entry) {
        if (entry.answer) return;
        auto& check = checks.emplace_back(SourceCheck::Check{&entry});
        const auto& source = entry.operation.wait_source;
        if (const auto* posix = std::get_if<PosixWait>(&source)) {
            const auto current = posix->current();
            if (current.descriptor >= 0) check.native_index = native.add(current, posix);
        } else if (const auto* windows = std::get_if<WindowsWait>(&source)) {
            check.native_index = native.add(*windows);
        } else if (const auto* external = std::get_if<ExternalWait>(&source)) {
            check.external = external->signal.get();
        }
    };
    if (only) {
        const auto entry = entries_.find(*only);
        if (entry != entries_.end()) add_check(entry->second);
    } else {
        for (auto& [sequence, entry] : entries_) add_check(entry);
    }
    // Live background work is watched and run on every full check, never on
    // the check of one cancellation. Work that is not live has nothing to do.
    std::vector<BackgroundWork*> live;
    if (!only) {
        for (auto* work : background_) {
            if (!work->live()) continue;
            live.push_back(work);
            for (const auto& interest : work->interests()) {
                if (interest.descriptor >= 0) static_cast<void>(native.add(interest));
            }
        }
    }
    native.wait(timeout_ms, backend);
    for (auto* work : live) work->run();
    for (auto& check : checks) {
        check.ready = check.native_index ? native.ready(*check.native_index) : !check.external || check.external->take();
    }

    std::optional<std::int64_t> now;
    for (const auto& check : checks) advance_ready(*check.entry, check.ready, now, only.has_value());
    native.clear();
    checks.clear();
    source_check_ = std::move(buffers);
}

void PendingRequests::advance_ready(Entry& entry, bool ready, std::optional<std::int64_t>& now,
                                    bool cancellation_probe) {
    auto& operation = entry.operation;
    if (!now && (operation.deadline != none || operation.wake_at)) now = clock_.now();
    const bool due = operation.deadline != none && operation.deadline <= *now;
    // A provider timer that has come due: attempt again, but never expire.
    const bool woken = operation.wake_at && std::chrono::steady_clock::now() >= entry.wake_floor &&
                       operation.wake_at(*now) <= *now;
    if (!ready && !due && !woken) return;
    auto answer = due && operation.expire_without_attempt ? std::optional(operation.expire())
                                                           : attempt_pending(operation, false, due || cancellation_probe);
    if (!answer && due) answer = operation.expire();
    if (answer) {
        entry.answer = std::move(*answer);
    } else if (woken && !ready) {
        entry.fruitless_wakes = std::min(entry.fruitless_wakes + 1, wake_backoff_steps);
        entry.wake_floor = std::chrono::steady_clock::now() + first_wake_backoff * (1 << (entry.fruitless_wakes - 1));
    } else if (ready) {
        entry.fruitless_wakes = 0;
    }
}

std::optional<PendingRequests::Done> PendingRequests::poll_external(
    std::uint64_t sequence, const std::shared_ptr<ExternalSignal>& signal) {
    if (!signal) return std::nullopt;
    const auto found = entries_.find(sequence);
    if (found == entries_.end()) return std::nullopt;
    auto& entry = found->second;
    const auto* external = std::get_if<ExternalWait>(&entry.operation.wait_source);
    if (!external || external->signal != signal) return std::nullopt;
    if (!entry.answer) {
        std::optional<std::int64_t> now;
        advance_ready(entry, signal->take(), now, false);
        if (!entry.answer) return std::nullopt;
    }
    Done done{sequence, std::move(*entry.answer), entry.cancelled};
#ifdef __linux__
    erase_persistent_linux(sequence);
#endif
    entries_.erase(found);
    return done;
}

std::vector<PendingRequests::Done> PendingRequests::collect() {
    std::vector<Done> done;
#ifdef __linux__
    if (persistent_) {
        auto& answers = persistent_->answers;
        done.reserve(answers.size());
        for (const auto sequence : answers) {
            const auto at = entries_.find(sequence);
            auto& entry = at->second;
            done.push_back({sequence, std::move(*entry.answer), entry.cancelled});
            entries_.erase(at);
        }
        answers.clear();
        return done;
    }
#endif
    for (auto at = entries_.begin(); at != entries_.end();) {
        if (at->second.answer) {
            done.push_back({at->first, std::move(*at->second.answer), at->second.cancelled});
#ifdef __linux__
            persistent_retry_ = true; // Removing an ineligible source may unlock the fast path.
#endif
            at = entries_.erase(at);
        } else {
            ++at;
        }
    }
    return done;
}

std::vector<PendingRequests::Done> PendingRequests::poll() {
    check(0);
    return collect();
}

namespace {

// A run that has waited on its event loop may go on on another thread, and a
// compiler may keep the address of a thread_local, that of errno included, for
// a whole function. So the wait and what follows it are calls of their own.
#if defined(_MSC_VER) && !defined(__clang__)
__declspec(noinline)
#else
[[gnu::noinline]]
#endif
platform::Waited wait_without_thread(std::span<const platform::DescriptorWait> waits,
                                     platform::WaitClock::time_point until) noexcept {
    return platform::wait_descriptors(waits, until);
}

} // namespace

bool PendingRequests::wait_on_event_loop(std::optional<std::int64_t> clock_deadline) {
#ifdef __linux__
    if (platform::current_blocking_hook() == nullptr || clock_.virtual_time() || background_live()) return false;
    constexpr std::size_t most = 64;
    std::array<platform::DescriptorWait, most> waits;
    if (entries_.size() > most) return false;
    std::size_t count = 0;
    auto earliest = clock_deadline.value_or(none);
    for (auto& [sequence, entry] : entries_) {
        const auto* posix = std::get_if<PosixWait>(&entry.operation.wait_source);
        if (entry.answer || entry.operation.wake_at || !posix || !posix->exclusive) return false;
        const auto current = posix->current();
        if (current.descriptor < 0) return false;
        const auto descriptor = static_cast<int>(current.descriptor);
        const bool fresh = posix->opens_descriptors && std::exchange(entry.loop_descriptor, descriptor) != descriptor;
        waits[count++] = {descriptor, poll_events(current.events), fresh};
        earliest = std::min(earliest, entry.operation.deadline);
    }
    if (count == 0 && earliest == none) return false;
    auto until = platform::WaitClock::time_point::max();
    if (earliest != none) {
        const auto now = clock_.now();
        if (earliest <= now) return false;
        const auto start = platform::WaitClock::now();
        const std::chrono::nanoseconds left(earliest - now);
        if (left < until - start) until = start + left;
    }
    if (wait_without_thread(std::span(waits).first(count), until) == platform::Waited::NotHere) return false;
    // One look at them all, as after a wait on this thread: what is ready by
    // now is attempted in the order of the requests.
    check_sources(0, std::nullopt, IoBackend::Poll);
    return true;
#else
    (void)clock_deadline;
    return false;
#endif
}

std::vector<PendingRequests::Done> PendingRequests::wait(std::optional<std::int64_t> clock_deadline) {
    if (wait_on_event_loop(clock_deadline)) return collect();
    check(0);
    if (auto done = collect(); !done.empty()) return done;
    if (!clock_.virtual_time() && platform::current_blocking_hook() != nullptr) {
        // A timer or a deadline of the run that is due already: there is
        // nothing to wait for, and the event loop is not given away.
        if (clock_deadline && *clock_deadline <= clock_.now()) return {};
        platform::before_blocking();
    }
    auto earliest = clock_deadline.value_or(none);
    bool has_native_wait = false;
    bool retry_soon = false;
    // The earliest provider wake-up (PendingOperation::wake_at). It stays
    // none, and every wait below is as it was, when no operation sets one.
    auto wake = none;
    std::optional<std::int64_t> wake_now;
    for (auto* work : background_) {
        // Work that is not live is neither watched nor run (check()).
        if (!work->live()) continue;
        for (const auto& interest : work->interests()) {
            if (interest.descriptor >= 0) has_native_wait = true;
        }
        if (!wake_now) wake_now = clock_.now();
        wake = std::min(wake, work->wake_at(*wake_now));
    }
#ifdef __linux__
    if (persistent_) {
        if (!persistent_->deadlines.empty()) earliest = std::min(earliest, persistent_->deadlines.begin()->first);
        has_native_wait = !persistent_->watches.empty();
    } else
#endif
    for (const auto& [sequence, entry] : entries_) {
        const auto& operation = entry.operation;
        earliest = std::min(earliest, operation.deadline);
        if (operation.wake_at) {
            if (!wake_now) wake_now = clock_.now();
            const auto floor = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                   entry.wake_floor - std::chrono::steady_clock::now()).count();
            wake = std::min(wake, std::max(operation.wake_at(*wake_now), *wake_now + std::max<std::int64_t>(floor, 0)));
        }
        if (waits_natively(operation.wait_source)) {
            has_native_wait = true;
        } else if (std::holds_alternative<ExternalWait>(operation.wait_source) || operation.deadline == none) {
            retry_soon = true;
        }
    }
    // A wake-up bounds the real wait only; it is never a clock deadline.
    const int wake_ms = wake == none ? -1 : milliseconds_until(wake, *wake_now);
    const auto bounded = [wake_ms](int timeout_ms) {
        if (wake_ms < 0) return timeout_ms;
        return timeout_ms < 0 ? wake_ms : std::min(timeout_ms, wake_ms);
    };
    if (clock_.virtual_time()) {
        if (earliest != none) {
            clock_.wait_until(earliest);
        } else if (has_native_wait) {
            check(bounded(retry_soon ? retry_ms : -1));
        } else if (retry_soon) {
            pause_briefly();
        } else if (wake_ms > 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(wake_ms));
        }
        check(0);
        return collect();
    }

    int timeout_ms = earliest == none ? -1 : milliseconds_until(earliest, clock_.now());
    if (retry_soon) timeout_ms = timeout_ms < 0 ? retry_ms : std::min(timeout_ms, retry_ms);
    if (wake != none && !has_native_wait && !retry_soon && (earliest == none || wake < earliest)) {
        // Only a provider wake-up is due before anything else: sleep until it.
        std::this_thread::sleep_for(std::chrono::milliseconds(wake_ms));
        check(0);
        return collect();
    }
    timeout_ms = bounded(timeout_ms);
    if (has_native_wait) {
        check(timeout_ms);
    } else {
        if (earliest != none && !retry_soon) {
            clock_.wait_until(earliest);
        } else if (retry_soon && timeout_ms != 0) {
            pause_briefly();
        }
        check(0);
    }
    return collect();
}

} // namespace neura::nvm
