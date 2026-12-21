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
                                                  std::span<const std::uint8_t> config, std::string& problem) {
    (void)executable;
    (void)arguments;
    (void)environment;
    (void)config;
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
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#ifdef __linux__
#include "nvm/tier1.hpp"
#include "server/worker_arena.hpp"

#include <dirent.h>
#include <link.h>
#include <sched.h>
#include <sys/mman.h>
#ifdef __GLIBC__
#include <malloc.h>
#endif

#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <set>
#include <sstream>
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
// The most the configuration snapshot may take, and the most in one message.
constexpr std::size_t max_config_bytes = 4 << 20;
constexpr std::size_t config_piece_bytes = 16 << 10;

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
#endif
}
// Whether this build runs under a sanitizer, whose reports find a function
// by the file that maps its address.
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
constexpr bool sanitized_build = true;
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer) || __has_feature(memory_sanitizer)
constexpr bool sanitized_build = true;
#else
constexpr bool sanitized_build = false;
#endif
#else
constexpr bool sanitized_build = false;
#endif

bool single_threaded() {
    DIR* tasks = ::opendir("/proc/self/task");
    if (tasks == nullptr) return false;
    int count = 0;
    while (const dirent* entry = ::readdir(tasks)) {
        if (entry->d_name[0] != '.') ++count;
    }
    ::closedir(tasks);
    return count == 1;
}

// The loaded objects by the path /proc/self/maps names them with: their
// real path, as a library may be loaded through a symbolic link.
int add_object_path(dl_phdr_info* info, std::size_t, void* data) {
    if (info->dlpi_name == nullptr || info->dlpi_name[0] != '/') return 0;
    if (char* real = ::realpath(info->dlpi_name, nullptr)) {
        static_cast<std::set<std::string>*>(data)->insert(real);
        std::free(real);
    }
    return 0;
}

// Replaces the 2 MiB pages of code within [start, end) with anonymous huge
// pages at the same address, with the same contents and protection. Leaves
// a range as it was when a step fails.
void copy_to_huge_pages(std::uintptr_t start, std::uintptr_t end) {
    constexpr std::uintptr_t huge = std::uintptr_t{2} << 20;
    start = (start + huge - 1) & ~(huge - 1);
    end &= ~(huge - 1);
    if (start >= end) return;
    const auto length = end - start;
    void* reserved = ::mmap(nullptr, length + huge, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (reserved == MAP_FAILED) return;
    const auto base = reinterpret_cast<std::uintptr_t>(reserved);
    const auto copy = (base + huge - 1) & ~(huge - 1);
    if (copy > base) ::munmap(reserved, copy - base);
    if (base + huge > copy) ::munmap(reinterpret_cast<void*>(copy + length), base + huge - copy);
    auto* target = reinterpret_cast<void*>(copy);
    if (::madvise(target, length, MADV_HUGEPAGE) != 0) {
        ::munmap(target, length);
        return;
    }
    std::memcpy(target, reinterpret_cast<const void*>(start), length);
    if (::mprotect(target, length, PROT_READ | PROT_EXEC) != 0 ||
        ::mremap(target, length, length, MREMAP_MAYMOVE | MREMAP_FIXED, reinterpret_cast<void*>(start)) == MAP_FAILED) {
        ::munmap(target, length);
    }
}

// A forked process shares its parent's anonymous memory through the page
// tables that fork copies, but maps a file's pages anew, with a page fault
// near each place it first reads. A worker runs code from about sixty
// places in the runtime library alone, at about 2 us a fault, a tenth of
// the cost of an isolated request. Fork copies a huge page of anonymous
// memory with one entry, where 4 KiB pages would cost it more than the
// faults they save. So copy the whole 2 MiB pages within the zygote's code
// into anonymous huge pages, which every worker then starts with mapped.
// They stay shared, as nothing writes them. The parts of the code outside
// such pages, and the libraries too small to hold one, stay mapped from
// their files.
//
// Profilers and sanitizers name a function by the file mapped at its
// address, which the copy does not have. A sanitizer build keeps the files,
// and so does a zygote started with NEURA_ZYGOTE_FILE_CODE=1, for a profile.
void map_code_in_huge_pages() {
    if (sanitized_build) return;
    if (const char* keep = std::getenv("NEURA_ZYGOTE_FILE_CODE"); keep != nullptr && std::string_view(keep) == "1") return;
    // Another thread could be running code while its pages move.
    if (!single_threaded()) return;
    // Without huge pages, fork would copy an entry for each 4 KiB page.
    {
        std::ifstream setting("/sys/kernel/mm/transparent_hugepage/enabled");
        std::string modes;
        std::getline(setting, modes);
        if (modes.empty() || modes.find("[never]") != std::string::npos) return;
    }
    std::set<std::string> objects;
    ::dl_iterate_phdr(add_object_path, &objects);
    if (char* executable = ::realpath("/proc/self/exe", nullptr)) {
        objects.insert(executable);
        std::free(executable);
    }
    std::vector<std::pair<std::uintptr_t, std::uintptr_t>> ranges;
    {
        std::ifstream maps("/proc/self/maps");
        std::string line;
        while (std::getline(maps, line)) {
            std::istringstream fields(line);
            std::string span, permissions, offset, device, inode, path;
            fields >> span >> permissions >> offset >> device >> inode;
            std::getline(fields >> std::ws, path);
            if (permissions != "r-xp" || inode == "0" || !objects.contains(path)) continue;
            const auto dash = span.find('-');
            if (dash == std::string::npos) continue;
            ranges.emplace_back(std::stoull(span.substr(0, dash), nullptr, 16),
                                std::stoull(span.substr(dash + 1), nullptr, 16));
        }
    }
    // Read the whole list before changing a mapping the list describes.
    for (const auto& [start, end] : ranges) copy_to_huge_pages(start, end);
}
// The configuration the host sends after the zygote's 'R'
// (ZygoteClient::start).
std::optional<worker::ConfigSnapshot> receive_config(int control) {
    const auto receive = [control](void* data, std::size_t size) {
        for (;;) {
            const auto got = ::recv(control, data, size, 0);
            if (got < 0 && errno == EINTR) continue;
            return got == static_cast<ssize_t>(size);
        }
    };
    std::uint32_t size = 0;
    if (!receive(&size, sizeof size) || size > max_config_bytes) return std::nullopt;
    std::vector<std::uint8_t> bytes(size);
    for (std::size_t at = 0; at < size; at += config_piece_bytes) {
        if (!receive(bytes.data() + at, std::min<std::size_t>(config_piece_bytes, size - at))) return std::nullopt;
    }
    return worker::decode_config_snapshot(bytes);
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
        }
    } catch (const std::exception& error) {
        std::cerr << "neura-server-host: worker zygote: " << error.what() << '\n';
        return 70;
    }
    map_code_in_huge_pages();
    release_free_memory();
    const unsigned char loaded = 'R';
    if (!send_all(control, &loaded, 1)) return 70;
    const auto config = receive_config(control);
    if (!config) return 70;
    // NEURA_WORKER_ARENA=off leaves workers on glibc's allocator; =report
    // has each say what it took. NEURA_WORKER_ARENA_BYTES sizes the region.
    const char* mode = std::getenv("NEURA_WORKER_ARENA");
    const bool arena = options.activate_arena != nullptr && !options.reuse &&
                       (mode == nullptr || std::string_view(mode) != "off");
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
                auto worker_options = options;
                // The host's socketpair is SOCK_NONBLOCK on both ends.
                worker_options.channel_nonblocking = true;
                worker_options.config = &*config;
                worker_options.refuse_assign = (flags & ZygoteClient::refuse_assign_flag) != 0;
                // A worker that ends after its request need not reuse what it
                // frees. A reusable one must, so it keeps glibc's allocator.
                const bool activated = arena && options.activate_arena(capacity);
                int status = 1;
                try {
                    status = serve_assignment(worker_options, *prepared, tiers ? &*tiers : nullptr);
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
                                                  std::span<const std::uint8_t> config, std::string& problem) {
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
    // Over the control channel, not the environment or the arguments, which
    // other processes can read: its size, then its bytes in pieces.
    std::uint32_t size = static_cast<std::uint32_t>(config.size());
    bool sent = config.size() <= max_config_bytes && send_all(pair[0], &size, sizeof size);
    for (std::size_t at = 0; sent && at < config.size(); at += config_piece_bytes) {
        sent = send_all(pair[0], config.data() + at, std::min(config_piece_bytes, config.size() - at));
    }
    if (!sent) {
        problem = "the zygote did not take the configuration";
        client->stop();
        return nullptr;
    }
    return client;
#else
    (void)executable;
    (void)arguments;
    (void)environment;
    (void)config;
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
