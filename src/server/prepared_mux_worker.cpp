#include "server/prepared_mux_worker.hpp"

#ifdef __linux__

#include "project/lock.hpp"
#include "server/process_confinement.hpp"
#include "server/prepared_mux_confinement.hpp"
#include "server/scoped_app_profile.hpp"
#include "server/worker_mux_loop.hpp"
#include "util/sha256.hpp"

#include <charconv>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <spawn.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <thread>

#if defined(__GLIBC__) && defined(__GLIBC_PREREQ)
#if __GLIBC_PREREQ(2, 34) && defined(SYS_close_range) && defined(SYS_seccomp) && defined(SECCOMP_FILTER_FLAG_TSYNC) && \
    ((defined(__x86_64__) && !defined(__ILP32__)) || defined(__AARCH64EL__))
#define NEURA_PREPARED_MUX_SPAWN
#endif
#endif

namespace neura::server::worker {
namespace {

using namespace std::chrono_literals;
constexpr std::size_t max_image_bytes = 32 * 1024 * 1024;
constexpr auto ready_magic = std::array<std::uint8_t, 4>{'N', 'M', '2', 'R'};
constexpr auto scoped_magic = std::array<std::uint8_t, 4>{'N', 'S', '2', 'R'};
constexpr auto reviewed_magic = std::array<std::uint8_t, 4>{'N', 'S', 'A', '1'};
constexpr auto isolated_fixture_magic = std::array<std::uint8_t, 4>{'N', 'I', 'D', '1'};
constexpr auto outbound_stream_magic = std::array<std::uint8_t, 4>{'N', 'O', 'S', '1'};
constexpr auto reviewed_stream_magic = std::array<std::uint8_t, 4>{'N', 'O', 'S', '2'};
constexpr auto scoped_stream_magic = std::array<std::uint8_t, 4>{'N', 'S', 'S', '2'};
constexpr auto credited_ingress_magic = std::array<std::uint8_t, 4>{'N', 'I', 'C', '1'};
constexpr auto bounded_ingress_magic = std::array<std::uint8_t, 4>{'N', 'I', 'B', '1'};
constexpr auto leased_duplex_magic = std::array<std::uint8_t, 4>{'N', 'D', 'L', '3'};
constexpr auto lookup_overlap_magic = std::array<std::uint8_t,4>{'N','L','O','4'};
constexpr auto lookup_fixture_magic = std::array<std::uint8_t,4>{'N','L','F','4'};
constexpr auto reviewed_lookup_magic = std::array<std::uint8_t,4>{'N','L','R','4'};
constexpr auto reviewed_lookup_abort_magic = std::array<std::uint8_t,4>{'N','L','A','4'};
constexpr auto reviewed_lookup_permit_magic = std::array<std::uint8_t,4>{'N','L','P','4'};
constexpr auto reviewed_lookup_capacity_magic = std::array<std::uint8_t,4>{'N','L','E','4'};
constexpr auto reviewed_lookup_renewal_magic = std::array<std::uint8_t,4>{'N','L','M','4'};
constexpr auto reviewed_lookup_wall_magic = std::array<std::uint8_t,4>{'N','L','T','4'};
constexpr auto leased_stream_magic = std::array<std::uint8_t, 4>{'N', 'S', 'L', '2'};
constexpr std::string_view scoped_fixture = "scoped-reference-fixture-v2";
constexpr std::uint64_t max_requests = MuxClock::anchor_count;
constexpr MuxLimits limits{3, 2048, 6144, 8, 24, 2, 1024};
constexpr int seals = F_SEAL_WRITE | F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL;

struct Fd {
    int value;
    ~Fd() { if (value >= 0) (void)::close(value); }
    int take() { return std::exchange(value, -1); }
};

[[noreturn]] void fail_errno(const char* reason) {
    throw std::system_error(errno, std::generic_category(), reason);
}

std::vector<std::uint8_t> read_image(int fd) {
    struct stat st{};
    if (::fstat(fd, &st) != 0) fail_errno("stat prepared image");
    if (!S_ISREG(st.st_mode) || st.st_size <= 0 || static_cast<std::uint64_t>(st.st_size) > max_image_bytes)
        throw std::invalid_argument("prepared worker needs a bounded regular image");
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(st.st_size));
    for (std::size_t done = 0; done < bytes.size();) {
        const auto count = ::pread(fd, bytes.data() + done, bytes.size() - done, static_cast<off_t>(done));
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) throw std::runtime_error("could not read a complete prepared image");
        done += static_cast<std::size_t>(count);
    }
    return bytes;
}

ImageDigest hash(std::span<const std::uint8_t> image) {
    util::Sha256 sha;
    sha.update(image);
    return sha.finish();
}

void copy_image(int fd, std::span<const std::uint8_t> bytes) {
    while (!bytes.empty()) {
        const auto count = ::write(fd, bytes.data(), bytes.size());
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) fail_errno("copy prepared image");
        bytes = bytes.subspan(static_cast<std::size_t>(count));
    }
    if (::fcntl(fd, F_ADD_SEALS, seals) != 0) fail_errno("seal prepared image");
}

bool wait_io(int fd, short events, Clock::time_point deadline, std::stop_token cancel = {}) {
    for (;;) {
        const auto ms = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now()).count();
        if (ms <= 0 || cancel.stop_requested()) return false;
        pollfd poll{fd, events, 0};
        const auto cap = cancel.stop_possible() ? 10 : INT32_MAX;
        const auto result = ::poll(&poll, 1, static_cast<int>(std::min<std::int64_t>(ms, cap)));
        if (result > 0) return !cancel.stop_requested();
        if (result < 0 && errno != EINTR) return false;
        if (!result && !cancel.stop_possible()) return false;
    }
}

void send_ready(int fd, const ImageDigest& digest, Clock::time_point deadline,
                const std::array<std::uint8_t, 4>& magic = ready_magic) {
    std::array<std::uint8_t, ready_magic.size() + ImageDigest{}.size()> ready{};
    std::copy(magic.begin(), magic.end(), ready.begin());
    std::copy(digest.begin(), digest.end(), ready.begin() + ready_magic.size());
    std::size_t done = 0;
    while (done < ready.size() && Clock::now() < deadline) {
        auto count = ::send(fd, ready.data() + done, ready.size() - done, MSG_DONTWAIT | MSG_NOSIGNAL);
        if (count > 0) done += static_cast<std::size_t>(count);
        else if (count < 0 && errno == EINTR) continue;
        else if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (!wait_io(fd, POLLOUT, deadline)) break;
        } else break;
    }
    if (done != ready.size()) throw std::runtime_error("could not announce prepared worker readiness");
}

bool actual_worker(msghdr& message, pid_t pid) {
    bool matched = false, unexpected = false;
    for (auto* item = CMSG_FIRSTHDR(&message); item; item = CMSG_NXTHDR(&message, item)) {
        if (item->cmsg_level == SOL_SOCKET && item->cmsg_type == SCM_CREDENTIALS &&
            item->cmsg_len == CMSG_LEN(sizeof(ucred)) && !matched) {
            ucred id{};
            std::memcpy(&id, CMSG_DATA(item), sizeof id);
            matched = id.pid == pid && id.uid == ::getuid() && id.gid == ::getgid();
            unexpected |= !matched;
        } else {
            unexpected = true;
            if (item->cmsg_level == SOL_SOCKET && item->cmsg_type == SCM_RIGHTS && item->cmsg_len >= CMSG_LEN(0)) {
                const auto bytes = item->cmsg_len - CMSG_LEN(0);
                for (std::size_t offset = 0; offset + sizeof(int) <= bytes; offset += sizeof(int)) {
                    int fd;
                    std::memcpy(&fd, CMSG_DATA(item) + offset, sizeof fd);
                    (void)::close(fd);
                }
            }
        }
    }
    return matched && !unexpected && !(message.msg_flags & (MSG_CTRUNC | MSG_TRUNC));
}

void receive_ready(int fd, pid_t pid, const ImageDigest& approved, Clock::time_point deadline, std::stop_token cancel,
                   const std::array<std::uint8_t, 4>& magic) {
    std::array<std::uint8_t, ready_magic.size() + ImageDigest{}.size()> bytes{};
    std::size_t have = 0;
    while (have < bytes.size() && wait_io(fd, POLLIN, deadline, cancel)) {
        iovec chunk{bytes.data() + have, bytes.size() - have};
        alignas(cmsghdr) std::array<char, CMSG_SPACE(sizeof(ucred))> control{};
        msghdr message{};
        message.msg_iov = &chunk;
        message.msg_iovlen = 1;
        message.msg_control = control.data();
        message.msg_controllen = control.size();
        const auto count = ::recvmsg(fd, &message, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
        if (count < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        if (count <= 0 || !actual_worker(message, pid)) break;
        have += static_cast<std::size_t>(count);
    }
    if (have != bytes.size() || Clock::now() >= deadline || cancel.stop_requested() ||
        !std::equal(magic.begin(), magic.end(), bytes.begin()) ||
        !std::equal(approved.begin(), approved.end(), bytes.begin() + ready_magic.size()))
        throw std::runtime_error("prepared worker startup did not authenticate the expected process and image");
    const int off = 0;
    if (::setsockopt(fd, SOL_SOCKET, SO_PASSCRED, &off, sizeof(off)) != 0) fail_errno("disable startup credentials");
}

bool default_child_reaping() {
    struct sigaction policy{};
    return ::sigaction(SIGCHLD, nullptr, &policy) == 0 && policy.sa_handler == SIG_DFL &&
           !(policy.sa_flags & SA_NOCLDWAIT);
}

bool approved_descriptors() {
#ifdef SYS_close_range
    if (::syscall(SYS_close_range, 5u, UINT32_MAX, 0u) != 0) return false;
#else
    return false;
#endif
    for (int fd = 0; fd < 3; ++fd) {
        struct stat state{};
        if (::fstat(fd, &state) != 0 || !S_ISCHR(state.st_mode) || major(state.st_rdev) != 1 || minor(state.st_rdev) != 3)
            return false;
    }
    return platform::set_no_inherit(PreparedMuxProcess::socket_fd) &&
           platform::set_no_inherit(PreparedMuxProcess::image_fd);
}

void startup_check(std::shared_ptr<const nvr::Image> image, Clock::time_point end) {
    nvm::ServerRequest check;
    check.kind = nvm::ServerRequest::startup_check;
    check.method = "GET";
    check.target = "/";
    check.scheme = "http";
    auto app = std::make_shared<BodylessAppExchange>(std::move(check), 1024, 512, false, /*startup=*/true);
    RequestExecution::Dispatch queue(1, nvm::ResourceBudget(nvm::ResourceBudget::unlimited()));
    std::optional<nvm::Event> last;
    auto services = BodylessAppExchange::providers(*image, app);
    auto run = std::make_unique<RequestExecution>(std::move(image), std::span<const std::string>{}, std::move(services),
                 RequestExecution::Limits{128, 200000, 65536}, [&](auto event) { last = std::move(event); });
    if (!queue.admit(run)) throw std::logic_error("could not admit prepared App startup check");
    while (queue.active() && Clock::now() < end &&
           queue.run_one([](RequestExecution& context, auto key, bool cancelled) { return context.step(key, cancelled, {}); })) {}
    const auto response = app->take_response();
    if (queue.active() || !last || last->kind != nvm::Event::Kind::Completed || last->status != 0 ||
        !response || response->status != 204 || !response->body.empty())
        throw std::runtime_error("prepared App did not pass the bounded startup check");
}

std::uint64_t number(std::string_view text) {
    std::uint64_t value = 0;
    const auto [last, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc{} || last != text.data() + text.size() || !value)
        throw std::invalid_argument("invalid prepared worker startup value");
    return value;
}

} // namespace

bool PreparedMuxProcess::spawn_supported() noexcept {
#ifdef NEURA_PREPARED_MUX_SPAWN
    return true;
#else
    return false;
#endif
}

PreparedMuxImage PreparedMuxImage::pin(const std::filesystem::path& image, const ImageDigest& approved) {
#ifdef NEURA_PREPARED_MUX_SPAWN
    Fd source{::open(image.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK)};
    if (source.value < 0) fail_errno("open approved App image");
    Fd sealed{::memfd_create("neura-prepared-image", MFD_CLOEXEC | MFD_ALLOW_SEALING)};
    if (sealed.value < 0) fail_errno("make prepared image");
    {
        const auto bytes = read_image(source.value);
        if (hash(bytes) != approved) throw std::invalid_argument("approved App image digest differs");
        copy_image(sealed.value, bytes);
    }
    (void)::close(source.take());
    return {sealed.take(), approved};
#else
    (void)image; (void)approved;
    throw std::runtime_error("prepared images require Linux sealed file support");
#endif
}

PreparedMuxImage::~PreparedMuxImage() { if (fd_ >= 0) (void)::close(fd_); }

PreparedMuxImage::PreparedMuxImage(PreparedMuxImage&& old) noexcept
    : fd_(std::exchange(old.fd_, -1)), digest_(old.digest_) {}

PreparedMuxProcess PreparedMuxProcess::start(const std::filesystem::path& executable,
                                              const std::filesystem::path& image, const ImageDigest& approved,
                                              std::size_t requests, Clock::time_point deadline) {
    if (Clock::now() >= deadline) throw std::invalid_argument("prepared worker startup deadline before pin");
    return start(executable, PreparedMuxImage::pin(image, approved), requests, deadline);
}

PreparedMuxProcess PreparedMuxProcess::start(const std::filesystem::path& executable, const PreparedMuxImage& image,
                                              std::size_t requests, Clock::time_point deadline, std::stop_token cancel) {
    return start_profile(executable, image, requests, deadline, cancel, Profile::BodylessApp);
}

PreparedMuxProcess PreparedMuxProcess::start_scoped_fixture(const std::filesystem::path& executable,
                                                            const PreparedMuxImage& image, std::size_t requests,
                                                            Clock::time_point deadline) {
    return start_profile(executable, image, requests, deadline, {}, Profile::ScopedFixture);
}

PreparedMuxProcess PreparedMuxProcess::start_reviewed_scoped_app(const PreparedMuxImage& image,
                                                                 Clock::time_point deadline, std::stop_token cancel) {
    return start_profile("/proc/self/exe", image, MuxClock::anchor_count, deadline, cancel, Profile::ReviewedScopedApp);
}

PreparedMuxProcess PreparedMuxProcess::start_isolated_dispatch_fixture(const PreparedMuxImage& image,
                                                                       std::size_t requests, Clock::time_point deadline,
                                                                       std::stop_token cancel) {
    return start_profile("/proc/self/exe", image, requests, deadline, cancel, Profile::IsolatedDispatchFixture);
}

PreparedMuxProcess PreparedMuxProcess::start_bounded_ingress_fixture(
        const PreparedMuxImage& image, std::size_t requests, Clock::time_point deadline) {
    return start_profile("/proc/self/exe", image, requests, deadline, {}, Profile::BoundedIngressFixture);
}

PreparedMuxProcess PreparedMuxProcess::start_credited_ingress(
        const PreparedMuxImage& image, std::size_t requests, Clock::time_point deadline) {
    return start_profile("/proc/self/exe", image, requests, deadline, {}, Profile::CreditedIngress);
}

PreparedMuxProcess PreparedMuxProcess::start_outbound_stream_fixture(const PreparedMuxImage& image,
                                                                     Clock::time_point deadline) {
    return start_profile("/proc/self/exe", image, 1, deadline, {}, Profile::OutboundStreamFixture);
}

PreparedMuxProcess PreparedMuxProcess::start_reviewed_stream(const PreparedMuxImage& image, Clock::time_point deadline) {
    return start_profile("/proc/self/exe", image, 1, deadline, {}, Profile::ReviewedOutboundStream);
}

PreparedMuxProcess PreparedMuxProcess::start_reviewed_scoped_stream(const PreparedMuxImage& image, Clock::time_point deadline) {
    return start_profile("/proc/self/exe", image, MuxClock::anchor_count, deadline, {}, Profile::ReviewedScopedStream);
}

PreparedMuxProcess PreparedMuxProcess::start_leased_scoped_stream(const PreparedMuxImage& image, Clock::time_point deadline) {
    return start_profile("/proc/self/exe", image, MuxClock::anchor_count, deadline, {}, Profile::LeasedScopedStream);
}

PreparedMuxProcess PreparedMuxProcess::start_leased_scoped_duplex(const PreparedMuxImage& image, Clock::time_point deadline) {
    return start_profile("/proc/self/exe", image, MuxClock::anchor_count, deadline, {}, Profile::LeasedScopedDuplex);
}

PreparedMuxProcess PreparedMuxProcess::start_lookup_transport_fixture(const PreparedMuxImage& image, Clock::time_point deadline) {
    return start_profile("/proc/self/exe", image, MuxClock::anchor_count, deadline, {}, Profile::LookupTransportFixture);
}

PreparedMuxProcess PreparedMuxProcess::start_lookup_overlap_fixture(const PreparedMuxImage& image, Clock::time_point deadline) {
    return start_profile("/proc/self/exe", image, MuxClock::anchor_count, deadline, {}, Profile::LookupOverlapFixture);
}

PreparedMuxProcess PreparedMuxProcess::start_reviewed_lookup_worker(const PreparedMuxImage& image,
                                                                       Clock::time_point deadline) {
    return start_profile("/proc/self/exe", image, MuxClock::anchor_count, deadline, {}, Profile::ReviewedLookupWorker);
}

PreparedMuxProcess PreparedMuxProcess::start_reviewed_lookup_abort(const PreparedMuxImage& image,
                                                                      Clock::time_point deadline) {
    return start_profile("/proc/self/exe", image, MuxClock::anchor_count, deadline, {}, Profile::ReviewedLookupAbort);
}

PreparedMuxProcess PreparedMuxProcess::start_reviewed_lookup_permit(const PreparedMuxImage& image,
                                                                       Clock::time_point deadline) {
    return start_profile("/proc/self/exe", image, MuxClock::anchor_count, deadline, {}, Profile::ReviewedLookupPermit);
}

PreparedMuxProcess PreparedMuxProcess::start_reviewed_lookup_capacity(const PreparedMuxImage& image,
                                                                         Clock::time_point deadline) {
    return start_profile("/proc/self/exe", image, MuxClock::anchor_count, deadline, {}, Profile::ReviewedLookupCapacity);
}

PreparedMuxProcess PreparedMuxProcess::start_reviewed_lookup_renewal(const PreparedMuxImage& image,
                                                                        Clock::time_point deadline) {
    return start_profile("/proc/self/exe", image, MuxClock::anchor_count, deadline, {}, Profile::ReviewedLookupRenewal);
}

PreparedMuxProcess PreparedMuxProcess::start_reviewed_lookup_wall(const PreparedMuxImage& image,
                                                                     Clock::time_point deadline) {
    return start_profile("/proc/self/exe", image, MuxClock::anchor_count, deadline, {}, Profile::ReviewedLookupWall);
}

PreparedMuxProcess PreparedMuxProcess::start_profile(const std::filesystem::path& executable, const PreparedMuxImage& image,
                                                      std::size_t requests, Clock::time_point deadline,
                                                      std::stop_token cancel, Profile profile) {
#ifdef NEURA_PREPARED_MUX_SPAWN
    if (cancel.stop_requested() || !executable.is_absolute() || image.fd_ < 0 || !requests || requests > max_requests || Clock::now() >= deadline ||
        ::getuid() != ::geteuid() || ::getgid() != ::getegid() || !default_child_reaping())
        throw std::invalid_argument("unsupported prepared worker launch or child-reaping policy");

    std::error_code error;
    const auto pair = platform::socket_pair(error);
    if (error) throw std::system_error(error, "create prepared worker channel");
    Fd host{pair[0]}, child{pair[1]};
    const int on = 1;
    if (::setsockopt(host.value, SOL_SOCKET, SO_PASSCRED, &on, sizeof(on)) != 0) fail_errno("enable startup credentials");

    Fd null{::open("/dev/null", O_RDWR | O_CLOEXEC)};
    if (null.value < 0) fail_errno("open null streams");
    // Move source fds outside the destination range before configuring the
    // child. Otherwise a low-numbered dup2 can overwrite a later source.
    Fd socket_source{::fcntl(child.value, F_DUPFD_CLOEXEC, 16)};
    Fd image_source{::fcntl(image.fd_, F_DUPFD_CLOEXEC, 16)};
    Fd null_source{::fcntl(null.value, F_DUPFD_CLOEXEC, 16)};
    if (socket_source.value < 0 || image_source.value < 0 || null_source.value < 0) fail_errno("pin worker descriptors");

    struct Actions {
        posix_spawn_file_actions_t list;
        Actions() {
            const auto error = ::posix_spawn_file_actions_init(&list);
            if (error) throw std::system_error(error, std::generic_category(), "prepare worker spawn actions");
        }
        ~Actions() { (void)::posix_spawn_file_actions_destroy(&list); }
    } actions;
    int code = 0;
    for (int i = 0; i < 5 && !code; ++i) {
        const int source_fd = i == socket_fd ? socket_source.value : i == image_fd ? image_source.value : null_source.value;
        code = ::posix_spawn_file_actions_adddup2(&actions.list, source_fd, i);
    }
    if (!code) code = ::posix_spawn_file_actions_addclosefrom_np(&actions.list, 5);
    if (code) throw std::system_error(code, std::generic_category(), "restrict worker spawn descriptors");
    auto digest = std::string(project::Sha256Digest::from_bytes(image.digest_).hex());
    auto request_count = std::to_string(requests);
    auto owner = std::to_string(::getpid());
    std::string option(command);
    auto program = executable.string();
    std::string role(profile == Profile::ReviewedScopedApp ? std::string_view(reviewed_scoped_role)
        : profile == Profile::IsolatedDispatchFixture ? std::string_view(isolated_dispatch_fixture_role)
        : profile == Profile::BoundedIngressFixture ? std::string_view(bounded_ingress_fixture_role)
        : profile == Profile::CreditedIngress ? std::string_view(credited_ingress_role)
        : profile == Profile::OutboundStreamFixture ? std::string_view(outbound_stream_fixture_role)
        : profile == Profile::ReviewedOutboundStream ? std::string_view(reviewed_stream_role)
        : profile == Profile::ReviewedScopedStream ? std::string_view(reviewed_scoped_stream_role)
        : profile == Profile::LeasedScopedStream ? std::string_view(leased_scoped_stream_role)
        : profile == Profile::LeasedScopedDuplex ? std::string_view(leased_scoped_duplex_role)
        : profile == Profile::LookupTransportFixture ? std::string_view(lookup_transport_fixture_role)
        : profile == Profile::LookupOverlapFixture ? std::string_view(lookup_overlap_fixture_role)
        : profile == Profile::ReviewedLookupWorker ? std::string_view(reviewed_lookup_worker_role)
        : profile == Profile::ReviewedLookupAbort ? std::string_view(reviewed_lookup_abort_role)
        : profile == Profile::ReviewedLookupPermit ? std::string_view(reviewed_lookup_permit_role)
        : profile == Profile::ReviewedLookupCapacity ? std::string_view(reviewed_lookup_capacity_role)
        : profile == Profile::ReviewedLookupRenewal ? std::string_view(reviewed_lookup_renewal_role)
        : profile == Profile::ReviewedLookupWall ? std::string_view(reviewed_lookup_wall_role) : scoped_fixture);
    char* argv[] = {program.data(), option.data(), digest.data(), request_count.data(), owner.data(),
                    profile != Profile::BodylessApp ? role.data() : nullptr, nullptr};
    char* env[] = {nullptr};
    pid_t pid = -1;
    if (Clock::now() >= deadline || cancel.stop_requested())
        throw std::runtime_error("prepared worker startup cancelled or expired before spawn");
    code = ::posix_spawn(&pid, executable.c_str(), &actions.list, nullptr, argv, env);
    if (code) throw std::system_error(code, std::generic_category(), "spawn prepared worker");
    // Keep no copy of the child's endpoint while waiting for Ready. An
    // early child exit must be visible as EOF, not after our deadline.
    (void)::close(child.take());
    (void)::close(socket_source.take());
    (void)::close(image_source.take());
    (void)::close(null_source.take());
    (void)::close(null.take());
    PreparedMuxProcess worker(host.take(), pid);
    receive_ready(worker.channel_, pid, image.digest_, deadline, cancel,
                  profile == Profile::ReviewedScopedApp ? reviewed_magic
                    : profile == Profile::ScopedFixture ? scoped_magic
                    : profile == Profile::IsolatedDispatchFixture ? isolated_fixture_magic
                    : profile == Profile::BoundedIngressFixture ? bounded_ingress_magic
                    : profile == Profile::CreditedIngress ? credited_ingress_magic
                    : profile == Profile::OutboundStreamFixture ? outbound_stream_magic
                    : profile == Profile::ReviewedOutboundStream ? reviewed_stream_magic
                    : profile == Profile::ReviewedScopedStream ? scoped_stream_magic
                    : profile == Profile::LeasedScopedStream ? leased_stream_magic
                    : profile == Profile::LeasedScopedDuplex ? leased_duplex_magic
                    : profile == Profile::LookupTransportFixture ? lookup_fixture_magic
                    : profile == Profile::LookupOverlapFixture ? lookup_overlap_magic
                    : profile == Profile::ReviewedLookupWorker ? reviewed_lookup_magic
                    : profile == Profile::ReviewedLookupAbort ? reviewed_lookup_abort_magic
                    : profile == Profile::ReviewedLookupPermit ? reviewed_lookup_permit_magic
                    : profile == Profile::ReviewedLookupCapacity ? reviewed_lookup_capacity_magic
                    : profile == Profile::ReviewedLookupRenewal ? reviewed_lookup_renewal_magic
                    : profile == Profile::ReviewedLookupWall ? reviewed_lookup_wall_magic : ready_magic);
    return worker;
#endif
    (void)executable; (void)image; (void)requests; (void)deadline; (void)cancel; (void)profile;
    throw std::runtime_error("prepared worker requires controlled posix_spawn closefrom support");
}

PreparedMuxProcess::PreparedMuxProcess(PreparedMuxProcess&& other) noexcept
    : channel_(std::exchange(other.channel_, -1)), pid_(std::exchange(other.pid_, -1)) {}

PreparedMuxProcess::~PreparedMuxProcess() {
    if (channel_ >= 0) (void)::close(channel_);
    terminate();
}

int PreparedMuxProcess::release_socket() noexcept { return std::exchange(channel_, -1); }

MuxClock::Anchors PreparedMuxProcess::receive_anchors(Clock::time_point deadline, std::stop_token cancel) {
    std::array<std::uint8_t, MuxClock::anchor_size> bytes{};
    std::size_t have = 0;
    while (have < bytes.size() && wait_io(channel_, POLLIN, deadline, cancel)) {
        const auto read = ::recv(channel_, bytes.data() + have, bytes.size() - have, MSG_DONTWAIT);
        if (read < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        if (read <= 0) break;
        have += static_cast<std::size_t>(read);
    }
    if (have == bytes.size() && Clock::now() < deadline && !cancel.stop_requested())
        if (auto anchors = MuxClock::decode_anchor(bytes)) return *anchors;
    throw std::runtime_error("prepared worker did not return a valid deadline anchor bank");
}

bool PreparedMuxProcess::reap_until(Clock::time_point deadline) {
    while (pid_ > 0 && Clock::now() < deadline) {
        int status = 0;
        const auto reaped = ::waitpid(pid_, &status, WNOHANG);
        if (reaped == pid_) { pid_ = -1; return WIFEXITED(status) && WEXITSTATUS(status) == 0; }
        if (reaped < 0 && errno != EINTR) { pid_ = -1; return false; }
        std::this_thread::sleep_for(1ms);
    }
    return false;
}

void PreparedMuxProcess::terminate() noexcept {
    if (pid_ <= 0) return;
    pid_t probe;
    do { probe = ::waitpid(pid_, nullptr, WNOHANG); } while (probe < 0 && errno == EINTR);
    if (probe == 0) {
        (void)::kill(pid_, SIGKILL);
        while (::waitpid(pid_, nullptr, 0) < 0 && errno == EINTR) {}
    }
    pid_ = -1;
}

namespace {
enum class PreparedRole { Existing, IsolatedFixture, OutboundFixture, ReviewedStream, ReviewedScopedStream, LeasedScopedStream, BoundedIngressFixture, CreditedIngress, LeasedScopedDuplex, LookupTransportFixture, LookupOverlapFixture, ReviewedLookupWorker, ReviewedLookupAbort, ReviewedLookupPermit, ReviewedLookupCapacity, ReviewedLookupRenewal, ReviewedLookupWall };

int run_prepared(int argc, char** argv, PreparedScopedFactory make_scoped, PreparedReviewedAppFactory make_reviewed,
                 PreparedRole explicit_role = PreparedRole::Existing) {
    const bool isolated_dispatch_fixture = explicit_role == PreparedRole::IsolatedFixture;
    const bool bounded_ingress_fixture = explicit_role == PreparedRole::BoundedIngressFixture;
    const bool credited_ingress = explicit_role == PreparedRole::CreditedIngress;
    const bool outbound_stream_fixture = explicit_role == PreparedRole::OutboundFixture;
    const bool reviewed_stream = explicit_role == PreparedRole::ReviewedStream;
    const bool scoped_stream = explicit_role == PreparedRole::ReviewedScopedStream;
    const bool leased_stream = explicit_role == PreparedRole::LeasedScopedStream;
    const bool leased_duplex = explicit_role == PreparedRole::LeasedScopedDuplex;
    const bool lookup_fixture = explicit_role == PreparedRole::LookupTransportFixture;
    const bool lookup_overlap = explicit_role == PreparedRole::LookupOverlapFixture;
    const bool reviewed_lookup = explicit_role == PreparedRole::ReviewedLookupWorker;
    const bool reviewed_lookup_abort = explicit_role == PreparedRole::ReviewedLookupAbort;
    const bool reviewed_lookup_permit = explicit_role == PreparedRole::ReviewedLookupPermit;
    const bool reviewed_lookup_capacity = explicit_role == PreparedRole::ReviewedLookupCapacity;
    const bool reviewed_lookup_renewal = explicit_role == PreparedRole::ReviewedLookupRenewal;
    const bool reviewed_lookup_wall = explicit_role == PreparedRole::ReviewedLookupWall;
    const bool scoped = make_scoped || make_reviewed;
    const bool private_role = scoped || isolated_dispatch_fixture || bounded_ingress_fixture || credited_ingress;
    const auto role = make_reviewed ? std::string_view(PreparedMuxProcess::reviewed_scoped_role)
        : isolated_dispatch_fixture ? std::string_view(PreparedMuxProcess::isolated_dispatch_fixture_role)
        : bounded_ingress_fixture ? std::string_view(PreparedMuxProcess::bounded_ingress_fixture_role)
        : credited_ingress ? std::string_view(PreparedMuxProcess::credited_ingress_role)
        : outbound_stream_fixture ? std::string_view(PreparedMuxProcess::outbound_stream_fixture_role)
        : reviewed_stream ? std::string_view(PreparedMuxProcess::reviewed_stream_role)
        : scoped_stream ? std::string_view(PreparedMuxProcess::reviewed_scoped_stream_role)
        : leased_stream ? std::string_view(PreparedMuxProcess::leased_scoped_stream_role)
        : leased_duplex ? std::string_view(PreparedMuxProcess::leased_scoped_duplex_role)
        : lookup_fixture ? std::string_view(PreparedMuxProcess::lookup_transport_fixture_role)
        : lookup_overlap ? std::string_view(PreparedMuxProcess::lookup_overlap_fixture_role)
        : reviewed_lookup ? std::string_view(PreparedMuxProcess::reviewed_lookup_worker_role)
        : reviewed_lookup_abort ? std::string_view(PreparedMuxProcess::reviewed_lookup_abort_role)
        : reviewed_lookup_permit ? std::string_view(PreparedMuxProcess::reviewed_lookup_permit_role)
        : reviewed_lookup_capacity ? std::string_view(PreparedMuxProcess::reviewed_lookup_capacity_role)
        : reviewed_lookup_renewal ? std::string_view(PreparedMuxProcess::reviewed_lookup_renewal_role)
        : reviewed_lookup_wall ? std::string_view(PreparedMuxProcess::reviewed_lookup_wall_role) : scoped_fixture;
    if (!PreparedMuxProcess::spawn_supported() || argc != (private_role ? 6 : 5) ||
        (private_role && std::string_view(argv[5]) != role))
        throw std::invalid_argument("prepared worker needs supported spawn and dedicated inherited descriptors");
    const auto requests = number(argv[3]), expected_parent = number(argv[4]);
    if (requests > max_requests || ((make_reviewed || scoped_stream || leased_stream || (leased_duplex || lookup_fixture || lookup_overlap || reviewed_lookup || reviewed_lookup_abort || reviewed_lookup_permit || reviewed_lookup_capacity || reviewed_lookup_renewal || reviewed_lookup_wall)) && requests != MuxClock::anchor_count) ||
        ((outbound_stream_fixture || reviewed_stream) && requests != 1) ||
        expected_parent != static_cast<std::uint64_t>(::getppid()) ||
        ::getuid() != ::geteuid() || ::getgid() != ::getegid() || !MuxClock::local_stream(PreparedMuxProcess::socket_fd))
        throw std::invalid_argument("invalid prepared worker supervisor or profile");
    std::error_code error;
    auto parent = platform::peer_pid(PreparedMuxProcess::socket_fd, error);
    if (!parent || *parent != ::getppid()) throw std::invalid_argument("prepared worker lacks its supervisor socket");
    if ((::environ && ::environ[0]) || !approved_descriptors())
        throw std::invalid_argument("prepared worker environment/descriptors did not pass confinement");
    confinement::confine_worker(true);
    rlimit core{};
    if (::prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0) != 1 || ::prctl(PR_GET_DUMPABLE, 0, 0, 0, 0) != 0 ||
        ::getrlimit(RLIMIT_CORE, &core) != 0 || core.rlim_cur != 0 || core.rlim_max != 0)
        throw std::runtime_error("prepared worker confinement did not activate");
    Fd channel{PreparedMuxProcess::socket_fd}, image_fd{PreparedMuxProcess::image_fd};
    const auto flags = ::fcntl(image_fd.value, F_GET_SEALS);
    if (flags < 0 || (flags & seals) != seals) throw std::invalid_argument("prepared worker requires a sealed image");
    auto bytes = read_image(image_fd.value);
    const auto actual = hash(bytes);
    if (project::Sha256Digest::from_bytes(actual).hex() != argv[2])
        throw std::invalid_argument("prepared worker did not receive the approved image");
    auto image = std::make_shared<const nvr::Image>(nvr::load(bytes));
    std::vector<std::uint8_t>{}.swap(bytes);
    (void)::close(image_fd.take());
    const auto boot_deadline = Clock::now() + 5s;
    const auto ready_fd = channel.value;
    if (scoped) {
        std::unique_ptr<PreparedScopedFixture> child;
        if (make_reviewed) {
            auto app = ScopedAppProfileV1::verify(std::move(image));
            child = make_reviewed(channel.take(), std::move(app), requests);
        } else child = make_scoped(channel.take(), std::move(image), requests);
        if (!child || !confinement::restrict_prepared_mux(ready_fd, child->wake_descriptor()))
            throw std::runtime_error("prepared scoped fixture kernel policy did not activate");
        child->check_ready(boot_deadline);
        send_ready(ready_fd, actual, boot_deadline, make_reviewed ? reviewed_magic
                   : outbound_stream_fixture ? outbound_stream_magic : reviewed_stream ? reviewed_stream_magic
                   : scoped_stream ? scoped_stream_magic : leased_stream ? leased_stream_magic
                   : leased_duplex ? leased_duplex_magic : lookup_fixture ? lookup_fixture_magic
                   : lookup_overlap ? lookup_overlap_magic : reviewed_lookup ? reviewed_lookup_magic
                   : reviewed_lookup_abort ? reviewed_lookup_abort_magic
                   : reviewed_lookup_permit ? reviewed_lookup_permit_magic
                   : reviewed_lookup_capacity ? reviewed_lookup_capacity_magic
                   : reviewed_lookup_renewal ? reviewed_lookup_renewal_magic
                   : reviewed_lookup_wall ? reviewed_lookup_wall_magic : scoped_magic);
        // The fixture supervisor owns its overall watchdog and drives
        // graceful shutdown. Do not roll the prepared App at a fixed age.
        return child->run(Clock::time_point::max()) ? 0 : 70;
    }
    WorkerMuxLoop loop(channel.take(), limits, 1024, 256, image, requests,
        isolated_dispatch_fixture ? WorkerMuxLoop::Profile::IsolatedDispatchFixture :
        bounded_ingress_fixture ? WorkerMuxLoop::Profile::BoundedIngressFixture :
        credited_ingress ? WorkerMuxLoop::Profile::CreditedIngress : WorkerMuxLoop::Profile::BodylessApp,
        WorkerMuxLoop::Deadlines::Conservative);
    if (!confinement::restrict_prepared_mux(ready_fd, loop.wake_descriptor()))
        throw std::runtime_error("prepared App kernel policy did not activate");
    startup_check(std::move(image), boot_deadline);
    send_ready(ready_fd, actual, boot_deadline, isolated_dispatch_fixture ? isolated_fixture_magic :
               bounded_ingress_fixture ? bounded_ingress_magic :
               credited_ingress ? credited_ingress_magic : ready_magic);
    const auto outcome = loop.run(Clock::now() + 15s);
    return outcome.reason == WorkerMuxLoop::Stop::Drained ? 0 : 70;
}
} // namespace

int run_prepared_mux_worker(int argc, char** argv) { return run_prepared(argc, argv, nullptr, nullptr); }

int run_prepared_scoped_fixture(int argc, char** argv, PreparedScopedFactory factory) {
    if (!factory) throw std::invalid_argument("missing prepared scoped test fixture");
    return run_prepared(argc, argv, factory, nullptr);
}

int run_prepared_outbound_stream_fixture(int argc, char** argv, PreparedScopedFactory factory) {
    if (!factory) throw std::invalid_argument("missing prepared outbound stream test fixture");
    return run_prepared(argc, argv, factory, nullptr, PreparedRole::OutboundFixture);
}

int run_prepared_reviewed_stream(int argc, char** argv, PreparedScopedFactory factory) {
    if (!factory) throw std::invalid_argument("missing prepared reviewed stream adapter");
    return run_prepared(argc, argv, factory, nullptr, PreparedRole::ReviewedStream);
}

int run_prepared_reviewed_scoped_stream(int argc, char** argv, PreparedScopedFactory factory) {
    if (!factory) throw std::invalid_argument("missing reviewed scoped streaming adapter");
    return run_prepared(argc, argv, factory, nullptr, PreparedRole::ReviewedScopedStream);
}

int run_prepared_leased_scoped_duplex(int argc, char** argv, PreparedScopedFactory factory) {
    if (!factory) throw std::invalid_argument("missing leased scoped duplex adapter");
    return run_prepared(argc, argv, factory, nullptr, PreparedRole::LeasedScopedDuplex);
}

int run_prepared_lookup_transport_fixture(int argc, char** argv, PreparedScopedFactory factory) {
    if (!factory) throw std::invalid_argument("missing prepared lookup transport fixture");
    return run_prepared(argc, argv, factory, nullptr, PreparedRole::LookupTransportFixture);
}

int run_prepared_lookup_overlap_fixture(int argc, char** argv, PreparedScopedFactory factory) {
    if (!factory) throw std::invalid_argument("missing prepared lookup overlap fixture");
    return run_prepared(argc, argv, factory, nullptr, PreparedRole::LookupOverlapFixture);
}

int run_prepared_reviewed_lookup_worker(int argc, char** argv, PreparedScopedFactory factory) {
    if (!factory) throw std::invalid_argument("missing reviewed prepared V4 worker adapter");
    return run_prepared(argc, argv, factory, nullptr, PreparedRole::ReviewedLookupWorker);
}

int run_prepared_reviewed_lookup_abort(int argc, char** argv, PreparedScopedFactory factory) {
    if (!factory) throw std::invalid_argument("missing reviewed prepared V4 ingress-abort adapter");
    return run_prepared(argc, argv, factory, nullptr, PreparedRole::ReviewedLookupAbort);
}

int run_prepared_reviewed_lookup_permit(int argc, char** argv, PreparedScopedFactory factory) {
    if (!factory) throw std::invalid_argument("missing reviewed prepared V4 controlled-Permit adapter");
    return run_prepared(argc, argv, factory, nullptr, PreparedRole::ReviewedLookupPermit);
}

int run_prepared_reviewed_lookup_capacity(int argc, char** argv, PreparedScopedFactory factory) {
    if (!factory) throw std::invalid_argument("missing reviewed prepared V4 escrow-Capacity adapter");
    return run_prepared(argc, argv, factory, nullptr, PreparedRole::ReviewedLookupCapacity);
}

int run_prepared_reviewed_lookup_renewal(int argc, char** argv, PreparedScopedFactory factory) {
    if (!factory) throw std::invalid_argument("missing reviewed prepared V4 escrow renewal adapter");
    return run_prepared(argc, argv, factory, nullptr, PreparedRole::ReviewedLookupRenewal);
}

int run_prepared_reviewed_lookup_wall(int argc, char** argv, PreparedScopedFactory factory) {
    if (!factory) throw std::invalid_argument("missing reviewed prepared V4 bounded-wall adapter");
    return run_prepared(argc, argv, factory, nullptr, PreparedRole::ReviewedLookupWall);
}

int run_prepared_leased_scoped_stream(int argc, char** argv, PreparedScopedFactory factory) {
    if (!factory) throw std::invalid_argument("missing leased scoped streaming adapter");
    return run_prepared(argc, argv, factory, nullptr, PreparedRole::LeasedScopedStream);
}

int run_prepared_reviewed_scoped_app(int argc, char** argv, PreparedReviewedAppFactory factory) {
    if (!factory) throw std::invalid_argument("missing reviewed scoped App factory");
    return run_prepared(argc, argv, nullptr, factory);
}

int run_prepared_credited_ingress(int argc, char** argv) {
    return run_prepared(argc, argv, nullptr, nullptr, PreparedRole::CreditedIngress);
}

int run_prepared_bounded_ingress_fixture(int argc, char** argv) {
    return run_prepared(argc, argv, nullptr, nullptr, PreparedRole::BoundedIngressFixture);
}

int run_prepared_isolated_dispatch_fixture(int argc, char** argv) {
    return run_prepared(argc, argv, nullptr, nullptr, PreparedRole::IsolatedFixture);
}

} // namespace neura::server::worker

#endif // __linux__
