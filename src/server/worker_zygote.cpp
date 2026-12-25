#include "server/worker_zygote.hpp"

#ifdef _WIN32
#include <chrono>
#include <iostream>

namespace neura::server {

// Windows has no fork, and cloning a process that uses the C runtime and
// Winsock is unsupported: workers start with exec (W27).
bool zygote_supported() { return false; }

int run_worker_zygote(const WorkerOptions& options) {
    (void)options;
    std::cerr << "neura-server-host: the worker zygote needs Linux\n";
    return 70;
}

std::unique_ptr<ZygoteClient> ZygoteClient::start(const std::filesystem::path& executable,
                                                  const std::vector<std::string>& arguments, char* const* environment,
                                                  std::string& problem) {
    (void)executable;
    (void)arguments;
    (void)environment;
    problem = "the worker zygote needs Linux";
    return nullptr;
}

ZygoteClient::~ZygoteClient() { stop(); }

// No ZygoteClient exists on Windows; 0 names no worker.
worker_pid ZygoteClient::fork_worker(int channel, unsigned char flags) {
    (void)channel;
    (void)flags;
    failed_ = true;
    return 0;
}

void ZygoteClient::stop() { control_ = -1; }

} // namespace neura::server
#else
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <poll.h>
#include <spawn.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#ifdef __linux__
#include "nvm/tier1.hpp"
#include "server/huge_segments.hpp"
#include "server/worker_arena.hpp"

#include <sched.h>
#ifdef __GLIBC__
#include <malloc.h>
#endif

#include <cstdint>
#include <cstdlib>
#include <string>
#include <string_view>
#include <vector>
#include <sys/prctl.h>
#include <sys/syscall.h>
#endif

extern char** environ;

namespace neura::server {
namespace {

#ifdef __linux__
void flush_output() {
    std::cout.flush();
    std::cerr.flush();
    std::fflush(nullptr);
}

bool send_all(int descriptor, const void* data, std::size_t size) {
    for (;;) {
        const auto sent = ::send(descriptor, data, size, MSG_NOSIGNAL);
        if (sent == static_cast<ssize_t>(size)) return true;
        if (sent < 0 && errno == EINTR) continue;
        return false;
    }
}

// Every worker writes the pages it allocates in, and a page the zygote
// wrote is copied on that first write, at about twice the cost of a fresh
// zero page. Preparing the image leaves most of the zygote's heap free but
// written. Return the free pages, so a worker's allocations land on fresh
// pages, and the zygote has less to copy on fork.
void release_free_memory() {
#ifdef __GLIBC__
    ::malloc_trim(0);
    // glibc sorts the chunks this leaves when it next serves a large block,
    // which writes to each of them. Have it do so here, once, and not in
    // every worker, whose heap asks for such a block at the start of its run.
    void* volatile block = std::malloc(std::size_t{1} << 20); // Volatile, or the compiler drops the pair.
    std::free(block);
#endif
}
#endif // The helpers serve the Linux zygote only.

// Waits up to `timeout` for `size` bytes, one message of the control channel.
bool receive_exact(int descriptor, void* data, std::size_t size, std::chrono::milliseconds timeout) {
    pollfd entry{descriptor, POLLIN, 0};
    for (;;) {
        const int ready = ::poll(&entry, 1, static_cast<int>(timeout.count()));
        if (ready < 0 && errno == EINTR) continue;
        if (ready <= 0) return false;
        const auto got = ::recv(descriptor, data, size, 0);
        if (got < 0 && errno == EINTR) continue;
        return got == static_cast<ssize_t>(size);
    }
}

} // namespace

bool zygote_supported() {
#ifdef __linux__
    return true;
#else
    return false;
#endif
}

int run_worker_zygote(const WorkerOptions& options) {
#ifdef __linux__
    // The zygote starts no proof later than this after its first, before
    // it reports the image loaded (hello-server's 146 hinted blocks take
    // 2.4 ms). Which blocks it reaches in that time depends on the clock;
    // that changes which blocks a worker finds lifted, not what it does.
    constexpr auto zygote_proof_time = std::chrono::milliseconds(200);
    constexpr int control = worker_channel_descriptor;
    ::prctl(PR_SET_NAME, "neura-zygote", 0, 0, 0);
    if (std::getenv("NEURA_ZYGOTE_BIND_NOW") != nullptr) {
        // ZygoteClient::start added both for the loader, which has used them.
        ::unsetenv("NEURA_ZYGOTE_BIND_NOW");
        ::unsetenv("LD_BIND_NOW");
    }
    std::optional<PreparedImage> prepared;
    std::optional<nvm::TierCache> tiers;
    try {
        prepared.emplace(prepare_image(options));
        // Decode hints and allocate the tables once, and prove the image's
        // hinted blocks here, so that each child inherits the
        // proofs through fork's copy-on-write mapping and does not make
        // them again on every request. Proving reads the image and runs
        // none of its code; what a child proves or compiles beyond this
        // changes its private copy only. The time is bounded: a block not
        // reached is proved by the workers that run it, as before.
        // Construct only after the image has reached its final address,
        // which the cache retains.
        if (options.tier.value_or(2) >= 1 && nvm::tier_ceiling() >= 1) {
            // Workers report no tier statistics: native code leaves its
            // statistics counters out, and runs tally nothing.
            nvm::TierOptions tier_options;
            tier_options.record_statistics = false;
            tiers.emplace(prepared->image, tier_options);
            tiers->prove_hints(std::chrono::steady_clock::now() + zygote_proof_time);
            // One run of a process can use the plans, so a worker that serves
            // several has none. Without them a worker decodes as it runs.
            if (!options.reuse) {
                try {
                    tiers->prepare_plans();
                } catch (const std::exception& error) {
                    std::cerr << "neura-server-host: worker zygote: no prepared plans: " << error.what() << '\n';
                }
            }
        }
    } catch (const std::exception& error) {
        std::cerr << "neura-server-host: worker zygote: " << error.what() << '\n';
        return 70;
    }
    // The services of a one-shot worker's run, which hold nothing of a
    // request. Declared after the image, whose end they must precede.
    const auto host = prepare_host(options, prepared->image);
    (void)map_segments_in_huge_pages();
    release_free_memory();
    const unsigned char loaded = 'R';
    if (!send_all(control, &loaded, 1)) return 70;
    // NEURA_WORKER_ARENA=off leaves workers on glibc's allocator; =report
    // has each say what it took. NEURA_WORKER_ARENA_BYTES sizes the region.
    const char* mode = std::getenv("NEURA_WORKER_ARENA");
    // The region, reserved whole, counts against a data or address-space
    // limit, so that a request that fits under the limit without it could
    // fail with it: under either limit there is none.
    const auto unlimited = [](int resource) {
        rlimit limit{};
        return ::getrlimit(resource, &limit) == 0 && limit.rlim_cur == RLIM_INFINITY;
    };
    const bool arena = options.activate_arena != nullptr && !options.reuse &&
                       (mode == nullptr || std::string_view(mode) != "off") && unlimited(RLIMIT_DATA) &&
                       unlimited(RLIMIT_AS);
    const bool report = arena && mode != nullptr && std::string_view(mode) == "report";
    const char* sized = std::getenv("NEURA_WORKER_ARENA_BYTES");
    const std::size_t capacity = sized != nullptr ? std::strtoull(sized, nullptr, 10) : worker_arena_bytes;
    for (;;) {
        unsigned char flags = 0;
        iovec io{&flags, 1};
        alignas(cmsghdr) char space[CMSG_SPACE(sizeof(int))];
        msghdr message{};
        message.msg_iov = &io;
        message.msg_iovlen = 1;
        message.msg_control = space;
        message.msg_controllen = sizeof space;
        const auto got = ::recvmsg(control, &message, MSG_CMSG_CLOEXEC);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) return got == 0 ? 0 : 70; // The host closed the channel, or it failed.
        int channel = -1;
        for (cmsghdr* entry = CMSG_FIRSTHDR(&message); entry != nullptr; entry = CMSG_NXTHDR(&message, entry)) {
            if (entry->cmsg_level == SOL_SOCKET && entry->cmsg_type == SCM_RIGHTS &&
                entry->cmsg_len == CMSG_LEN(sizeof(int))) {
                std::memcpy(&channel, CMSG_DATA(entry), sizeof(int));
            }
        }
        std::int32_t reply = -EBADF;
        if (channel >= 0) {
            flush_output();
            // CLONE_PARENT: the worker is a child of the host, not of the
            // zygote. With no new stack the call returns twice, as fork does.
            // The zygote has one thread and holds no lock here.
            const long child = ::syscall(SYS_clone, CLONE_PARENT | SIGCHLD, nullptr, nullptr, nullptr, nullptr);
            if (child == 0) {
                // dup2 onto descriptor 3 closes the control channel.
                ::dup2(channel, worker_channel_descriptor);
                ::close(channel);
                ::prctl(PR_SET_NAME, "neura-worker", 0, 0, 0);
                // A worker that ends after its request need not reuse what it
                // frees. A reusable one must, so it keeps glibc's allocator.
                // Before the worker's first allocation: glibc would serve that
                // from the zygote's free lists, whose pages it writes.
                const bool activated = arena && options.activate_arena(capacity);
                auto worker_options = options;
                worker_options.leaves_at_once = true;
                // The host's socketpair is SOCK_NONBLOCK on both ends.
                worker_options.channel_nonblocking = true;
                worker_options.refuse_assign = (flags & ZygoteClient::refuse_assign_flag) != 0;
                int status = 1;
                try {
                    status = serve_assignment(worker_options, *prepared, tiers ? &*tiers : nullptr, host.get());
                } catch (const std::exception& error) {
                    std::cerr << "neura-server-host: " << error.what() << '\n';
                }
                if (report && activated) {
                    std::cerr << "neura-server-host: worker arena: " << options.arena_used() << " bytes\n";
                }
                flush_output();
                ::_exit(status);
            }
            reply = child < 0 ? -errno : static_cast<std::int32_t>(child);
            ::close(channel);
        }
        unsigned char bytes[4];
        for (int i = 0; i < 4; ++i) bytes[i] = static_cast<unsigned char>(static_cast<std::uint32_t>(reply) >> (8 * i));
        if (!send_all(control, bytes, sizeof bytes)) return 70;
    }
#else
    (void)options;
    std::cerr << "neura-server-host: the worker zygote needs Linux\n";
    return 70;
#endif
}

std::unique_ptr<ZygoteClient> ZygoteClient::start(const std::filesystem::path& executable,
                                                  const std::vector<std::string>& arguments, char* const* environment,
                                                  std::string& problem) {
#ifdef __linux__
    int pair[2];
    if (::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair) != 0) {
        problem = std::string("socketpair: ") + std::strerror(errno);
        return nullptr;
    }
    // dup2 onto the control descriptor clears close-on-exec, except when the
    // descriptor is already that number.
    if (pair[1] == worker_channel_descriptor) {
        const int moved = ::fcntl(pair[1], F_DUPFD_CLOEXEC, worker_channel_descriptor + 1);
        ::close(pair[1]);
        pair[1] = moved;
    }
    std::vector<std::string> words{executable.string(), "--zygote"};
    words.insert(words.end(), arguments.begin(), arguments.end());
    std::vector<char*> argv;
    for (auto& word : words) argv.push_back(word.data());
    argv.push_back(nullptr);
    // The dynamic loader binds every function of the zygote when it starts,
    // once, rather than on a worker's first call of each, in every worker
    // (a symbol lookup and a written page each). The zygote removes the two
    // variables from its environment before it runs anything, so a program
    // that reads the environment finds only what it was given.
    std::vector<char*> variables;
    bool bind_now = false;
    for (char* const* entry = environment; entry != nullptr && *entry != nullptr; ++entry) {
        if (std::string_view(*entry).starts_with("LD_BIND_NOW=")) bind_now = true;
        variables.push_back(*entry);
    }
    static char bind_now_variable[] = "LD_BIND_NOW=1";
    static char bind_now_marker[] = "NEURA_ZYGOTE_BIND_NOW=1";
    if (!bind_now) {
        variables.push_back(bind_now_variable);
        variables.push_back(bind_now_marker);
    }
    variables.push_back(nullptr);
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, pair[1], worker_channel_descriptor);
    // The image's console output goes to the host's standard error.
    posix_spawn_file_actions_adddup2(&actions, 2, 1);
    pid_t pid = -1;
    const int error = ::posix_spawn(&pid, executable.c_str(), &actions, nullptr, argv.data(), variables.data());
    posix_spawn_file_actions_destroy(&actions);
    ::close(pair[1]);
    if (error != 0) {
        ::close(pair[0]);
        problem = std::string("posix_spawn: ") + std::strerror(error);
        return nullptr;
    }
    std::unique_ptr<ZygoteClient> client(new ZygoteClient(pid, pair[0]));
    unsigned char loaded = 0;
    if (!receive_exact(pair[0], &loaded, 1, std::chrono::seconds(60)) || loaded != 'R') {
        problem = "the zygote did not load the image";
        client->stop();
        return nullptr;
    }
    return client;
#else
    (void)executable;
    (void)arguments;
    (void)environment;
    problem = "the worker zygote needs Linux";
    return nullptr;
#endif
}

ZygoteClient::~ZygoteClient() { stop(); }

pid_t ZygoteClient::fork_worker(int channel, unsigned char flags) {
    std::lock_guard lock(mutex_);
    if (control_ < 0) return -1;
    iovec io{&flags, 1};
    alignas(cmsghdr) char space[CMSG_SPACE(sizeof(int))]{};
    msghdr message{};
    message.msg_iov = &io;
    message.msg_iovlen = 1;
    message.msg_control = space;
    message.msg_controllen = sizeof space;
    cmsghdr* entry = CMSG_FIRSTHDR(&message);
    entry->cmsg_level = SOL_SOCKET;
    entry->cmsg_type = SCM_RIGHTS;
    entry->cmsg_len = CMSG_LEN(sizeof(int));
    std::memcpy(CMSG_DATA(entry), &channel, sizeof(int));
    ssize_t sent;
    do {
        sent = ::sendmsg(control_, &message, MSG_NOSIGNAL);
    } while (sent < 0 && errno == EINTR);
    unsigned char bytes[4];
    if (sent != 1 || !receive_exact(control_, bytes, sizeof bytes, std::chrono::seconds(10))) {
        failed_ = true;
        return -1;
    }
    std::uint32_t value = 0;
    for (int i = 0; i < 4; ++i) value |= static_cast<std::uint32_t>(bytes[i]) << (8 * i);
    const auto reply = static_cast<std::int32_t>(value);
    // A negative reply is the errno of a failed fork; the zygote itself is
    // still usable.
    return reply > 0 ? static_cast<pid_t>(reply) : -1;
}

void ZygoteClient::stop() {
    std::lock_guard lock(mutex_);
    if (control_ >= 0) {
        ::close(control_);
        control_ = -1;
    }
    if (pid_ > 0) {
        ::kill(pid_, SIGKILL);
        int status = 0;
        while (::waitpid(pid_, &status, 0) < 0 && errno == EINTR) {}
        pid_ = -1;
    }
}

} // namespace neura::server
#endif
