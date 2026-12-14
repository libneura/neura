#pragma once

#ifdef __linux__

#include "server/worker_mux_clock.hpp"

#include <filesystem>
#include <memory>
#include <stop_token>
#include <sys/types.h>

namespace neura::server { class ScopedAppProfileV1; }

namespace neura::server::worker {

// A reviewed image frozen once in a sealed descriptor. An authenticated
// replacement never reopens the approval pathname.
class PreparedMuxImage {
public:
    static PreparedMuxImage pin(const std::filesystem::path&, const ImageDigest&);
    ~PreparedMuxImage();
    PreparedMuxImage(PreparedMuxImage&& old) noexcept;
    PreparedMuxImage(const PreparedMuxImage&) = delete;
    PreparedMuxImage& operator=(const PreparedMuxImage&) = delete;
private:
    friend class PreparedMuxProcess;
    PreparedMuxImage(int fd, ImageDigest digest) : fd_(fd), digest_(digest) {}
    int fd_;
    ImageDigest digest_;
};

// A directly spawned experimental App worker. It owns reaping and does
// not register in any global child reaper. This is not a production
// serve option, and same-user process separation is not a sandbox.
class PreparedMuxProcess {
public:
    static constexpr int socket_fd = 3, image_fd = 4;
    static constexpr auto command = "--nwm2-prepared-worker";
    static constexpr auto reviewed_scoped_role = "scoped-reference-reviewed-v1";
    static constexpr auto isolated_dispatch_fixture_role = "isolated-reference-dispatch-fixture-v1";
    static constexpr auto bounded_ingress_fixture_role = "isolated-bounded-app-ingress-fixture-v1";
    static constexpr auto credited_ingress_role = "isolated-credited-app-ingress-v1";
    static constexpr auto outbound_stream_fixture_role = "serial-outbound-stream-fixture-v1";
    static constexpr auto reviewed_stream_role = "serial-outbound-reviewed-v1";
    static constexpr auto reviewed_scoped_stream_role = "scoped-outbound-reviewed-v2";
    static constexpr auto leased_scoped_stream_role = "scoped-outbound-reviewed-leased-v2";
    static constexpr auto leased_scoped_duplex_role = "scoped-duplex-reviewed-leased-v3";
    static constexpr auto lookup_transport_fixture_role = "scoped-lookup-prepared-fixture-v4";
    static constexpr auto lookup_overlap_fixture_role = "scoped-lookup-overlap-fixture-v4";
    static constexpr auto reviewed_lookup_worker_role = "scoped-lookup-reviewed-prepared-v4";
    static constexpr auto reviewed_lookup_abort_role = "scoped-lookup-reviewed-prepared-v4-ingress-abort";
    static constexpr auto reviewed_lookup_permit_role = "scoped-lookup-reviewed-prepared-v4-controlled-permit";
    static constexpr auto reviewed_lookup_capacity_role = "scoped-lookup-reviewed-prepared-v4-escrow-capacity";
    static constexpr auto reviewed_lookup_renewal_role = "scoped-lookup-reviewed-prepared-v4-escrow-renewal";
    static constexpr auto reviewed_lookup_wall_role = "scoped-lookup-reviewed-prepared-v4-bounded-wall";

    static bool spawn_supported() noexcept;
    static PreparedMuxProcess start(const std::filesystem::path& host_executable, const std::filesystem::path& image,
                                    const ImageDigest& approved, std::size_t requests, Clock::time_point deadline);

    static PreparedMuxProcess start(const std::filesystem::path& host_executable, const PreparedMuxImage&,
                                    std::size_t requests, Clock::time_point deadline, std::stop_token cancel = {});
    static PreparedMuxProcess start_scoped_fixture(const std::filesystem::path& test_executable, const PreparedMuxImage&,
                                                   std::size_t requests, Clock::time_point deadline);

    // Internal self-exec only, with separately authenticated readiness.
    // The caller must already hold an explicitly authorized sealed digest.
    static PreparedMuxProcess start_reviewed_scoped_app(const PreparedMuxImage&,
                                                        Clock::time_point deadline, std::stop_token cancel = {});

    static PreparedMuxProcess start_isolated_dispatch_fixture(const PreparedMuxImage&, std::size_t requests,
                                                               Clock::time_point deadline, std::stop_token cancel = {});

    static PreparedMuxProcess start_bounded_ingress_fixture(const PreparedMuxImage&, std::size_t requests,
                                                            Clock::time_point deadline);
    static PreparedMuxProcess start_credited_ingress(const PreparedMuxImage&, std::size_t requests,
                                                    Clock::time_point deadline);
    static PreparedMuxProcess start_outbound_stream_fixture(const PreparedMuxImage&, Clock::time_point deadline);
    static PreparedMuxProcess start_reviewed_stream(const PreparedMuxImage&, Clock::time_point deadline);
    static PreparedMuxProcess start_reviewed_scoped_stream(const PreparedMuxImage&, Clock::time_point deadline);
    static PreparedMuxProcess start_leased_scoped_stream(const PreparedMuxImage&, Clock::time_point deadline);

    static PreparedMuxProcess start_leased_scoped_duplex(const PreparedMuxImage&, Clock::time_point deadline);
    static PreparedMuxProcess start_lookup_transport_fixture(const PreparedMuxImage&, Clock::time_point deadline);
    static PreparedMuxProcess start_lookup_overlap_fixture(const PreparedMuxImage&, Clock::time_point deadline);
    // Dedicated noninstalled dispatcher only; this role has independent Ready.
    static PreparedMuxProcess start_reviewed_lookup_worker(const PreparedMuxImage&, Clock::time_point deadline);
    static PreparedMuxProcess start_reviewed_lookup_abort(const PreparedMuxImage&, Clock::time_point deadline);
    static PreparedMuxProcess start_reviewed_lookup_permit(const PreparedMuxImage&, Clock::time_point deadline);
    static PreparedMuxProcess start_reviewed_lookup_capacity(const PreparedMuxImage&, Clock::time_point deadline);
    static PreparedMuxProcess start_reviewed_lookup_renewal(const PreparedMuxImage&, Clock::time_point deadline);
    static PreparedMuxProcess start_reviewed_lookup_wall(const PreparedMuxImage&, Clock::time_point deadline);

    ~PreparedMuxProcess();
    PreparedMuxProcess(PreparedMuxProcess&& other) noexcept;
    PreparedMuxProcess& operator=(PreparedMuxProcess&&) = delete;
    PreparedMuxProcess(const PreparedMuxProcess&) = delete;
    PreparedMuxProcess& operator=(const PreparedMuxProcess&) = delete;

    int release_socket() noexcept;
    MuxClock::Anchors receive_anchors(Clock::time_point deadline, std::stop_token cancel = {});
    pid_t pid() const noexcept { return pid_; }
    bool reap_until(Clock::time_point deadline);
    void terminate() noexcept;

private:
    enum class Profile { BodylessApp, ScopedFixture, ReviewedScopedApp, IsolatedDispatchFixture, OutboundStreamFixture, ReviewedOutboundStream, ReviewedScopedStream, LeasedScopedStream, BoundedIngressFixture, CreditedIngress, LeasedScopedDuplex, LookupTransportFixture, LookupOverlapFixture, ReviewedLookupWorker, ReviewedLookupAbort, ReviewedLookupPermit, ReviewedLookupCapacity, ReviewedLookupRenewal, ReviewedLookupWall };
    static PreparedMuxProcess start_profile(const std::filesystem::path&, const PreparedMuxImage&,
                                             std::size_t, Clock::time_point, std::stop_token, Profile);
    PreparedMuxProcess(int channel, pid_t pid) : channel_(channel), pid_(pid) {}
    int channel_;
    pid_t pid_;
};

int run_prepared_mux_worker(int argc, char** argv);

// Only a dedicated test executable supplies this factory. The installed
// worker entry never accepts a different profile, descriptors or policy.
class PreparedScopedFixture {
public:
    virtual ~PreparedScopedFixture() = default;
    virtual int wake_descriptor() const = 0;
    virtual void check_ready(Clock::time_point) = 0;
    virtual bool run(Clock::time_point) = 0;
};
using PreparedScopedFactory = std::unique_ptr<PreparedScopedFixture>(*)(
    int channel, std::shared_ptr<const nvr::Image>, std::size_t request_limit);
int run_prepared_scoped_fixture(int argc, char** argv, PreparedScopedFactory);
int run_prepared_outbound_stream_fixture(int argc, char** argv, PreparedScopedFactory);
int run_prepared_reviewed_stream(int argc, char** argv, PreparedScopedFactory);
int run_prepared_reviewed_scoped_stream(int argc, char** argv, PreparedScopedFactory);
int run_prepared_leased_scoped_stream(int argc, char** argv, PreparedScopedFactory);
int run_prepared_leased_scoped_duplex(int argc, char** argv, PreparedScopedFactory);
int run_prepared_lookup_transport_fixture(int argc, char** argv, PreparedScopedFactory);
int run_prepared_lookup_overlap_fixture(int argc, char** argv, PreparedScopedFactory);
int run_prepared_reviewed_lookup_worker(int argc, char** argv, PreparedScopedFactory);
int run_prepared_reviewed_lookup_abort(int argc, char** argv, PreparedScopedFactory);
int run_prepared_reviewed_lookup_permit(int argc, char** argv, PreparedScopedFactory);
int run_prepared_reviewed_lookup_capacity(int argc, char** argv, PreparedScopedFactory);
int run_prepared_reviewed_lookup_renewal(int argc, char** argv, PreparedScopedFactory);
int run_prepared_reviewed_lookup_wall(int argc, char** argv, PreparedScopedFactory);

using PreparedReviewedAppFactory = std::unique_ptr<PreparedScopedFixture>(*)(
    int channel, ScopedAppProfileV1, std::size_t request_limit);
// Only a dedicated internal entry calls this function. The serial
// installed entry remains unable to activate either scoped role.
int run_prepared_reviewed_scoped_app(int argc, char** argv, PreparedReviewedAppFactory);
int run_prepared_isolated_dispatch_fixture(int argc, char** argv);
int run_prepared_bounded_ingress_fixture(int argc, char** argv);
int run_prepared_credited_ingress(int argc, char** argv);


} // namespace neura::server::worker

#endif // __linux__
