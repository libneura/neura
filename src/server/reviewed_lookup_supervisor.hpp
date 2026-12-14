#pragma once

#ifdef __linux__
#include "server/reviewed_lookup_http.hpp"

#include <poll.h>
#include <sys/wait.h>

namespace neura::server {

// Private finite supervisor, not a listener or auto-restart loop. Each
// active incarnation is separately authenticated against immutable config.
// The old physical tail owns no data/wire authority in its replacement.
class ReviewedLookupSupervisor final {
public:
    using Clock=ReviewedLookupHttp::Clock;
    enum class Role { EscrowCapacity, BoundedWall };
    struct Policy {
        unsigned host_owners=2;
        Role role=Role::EscrowCapacity;
    };
    // A local reactor-owner observation, not a listener or a guarantee
    // that an observed running process will survive the next operation.
    enum class Readiness { Ready, Saturated, Renewing, Draining, Unavailable, Stale };
    struct Status {
        Readiness readiness=Readiness::Unavailable;
        std::optional<std::uint64_t> incarnation;
        std::optional<pid_t> pid;
        std::size_t transports=0,requests=0,anchors_remaining=0;
        bool physical_debt=false;
    };
    struct Snapshot {
        std::optional<std::uint64_t> active,retired;
        std::uint64_t blocking_reserved, blocking_retained, provider_retained;
        std::uint64_t child_permits, executor_slots, wake_fd_slots, host_owner_limit;
        std::uint64_t child_reserved, executor_reserved, wake_fd_reserved;
    };

    ReviewedLookupSupervisor(worker::PreparedMuxImage image,std::string catalog,std::string approved_pin)
        : ReviewedLookupSupervisor(std::move(image),std::move(catalog),std::move(approved_pin),Policy{}) {}
    ReviewedLookupSupervisor(worker::PreparedMuxImage image,std::string catalog,std::string approved_pin,Policy policy)
        : ReviewedLookupSupervisor(std::move(image),std::move(catalog),std::move(approved_pin),
            [](std::uint64_t id,std::string bytes,std::string_view digest) {
                return private_lookup::Owner(id,std::move(bytes),digest);
            },policy) {}
    ~ReviewedLookupSupervisor() {
        // A caller token may outlive the supervisor. Stop process/wire
        // authority on the reactor owner before other threads can become
        // the last alias; infrastructure still belongs to the bundle.
        if (owner_!=std::this_thread::get_id()) std::terminate();
        if (active_ && active_->http.pid()>=0) {
            (void)active_->http.fail_closed();
            if (active_->http.pid()<0) active_->process.reset();
        }
    }
    ReviewedLookupSupervisor(const ReviewedLookupSupervisor&)=delete;
    ReviewedLookupSupervisor& operator=(const ReviewedLookupSupervisor&)=delete;

    // The connection owner holds its shared token through all callbacks.
    // A retired service is already draining and can't accept another owner.
    std::shared_ptr<ReviewedLookupHttp> start(Clock::time_point ready_by) {
        require_owner();
        if (active_ || Clock::now()>=ready_by) return {};
        // Reserve before spawning or provisioning the executor/watch. The
        // retained infrastructure shell is not the physical SQLite job.
        auto process=host_capacity_.try_reserve(process_charge());
        if (!process) return {};
        auto infrastructure=host_capacity_.try_reserve(infrastructure_charge());
        if (!infrastructure) return {};
        if (!process->commit() || !infrastructure->commit())
            throw std::logic_error("lookup supervisor lost host admission reservations");
        const auto mode=policy_.role==Role::BoundedWall ? ReviewedLookupHttp::Relay::Mode::EscrowWallLease :
                                                        ReviewedLookupHttp::Relay::Mode::EscrowCapacity;
        active_=std::make_shared<Generation>(std::move(*infrastructure),std::move(*process),
                image_,catalog_,approved_pin_,ready_by,factory_,mode,physical_capacity_);
        // No separate allocation or uncharged alias: every original
        // responder keeps the resources of exactly its own generation.
        return std::shared_ptr<ReviewedLookupHttp>(active_,&active_->http);
    }

    Status status(std::optional<std::uint64_t> exact_incarnation={}) {
        require_owner();
        if (!active_) {
            Status result;
            if (exact_incarnation) result.readiness=Readiness::Stale;
            return result;
        }
        auto& http=active_->http;
        const auto current=http.incarnation();
        if (exact_incarnation && *exact_incarnation!=current) {
            Status result;
            result.readiness=Readiness::Stale;
            return result;
        }
        return detail_status(http);
    }

    bool begin_drain(std::uint64_t exact_incarnation) {
        require_owner();
        if (!active_ || active_->http.incarnation()!=exact_incarnation) return false;
        auto& http=active_->http;
        const auto state=detail_status(http).readiness;
        if (state==Readiness::Unavailable || state==Readiness::Draining || state==Readiness::Renewing) return false;
        http.begin_drain();
        return true;
    }

    bool retire_failed(std::uint64_t exact_incarnation) {
        require_owner();
        if (retired_ || !active_ || active_->http.incarnation()!=exact_incarnation ||
            !active_->http.ended_and_detached(true)) return false;
        active_->process.reset(); // Exact reap and transport/request detach already checked.
        retired_=std::move(active_);
        return true;
    }

    bool finish_drained(std::uint64_t exact_incarnation) {
        require_owner();
        if (!active_ || active_->http.incarnation()!=exact_incarnation ||
            !active_->http.ended_and_detached(false)) return false;
        active_->process.reset();
        if (active_.use_count()!=1) return false;
        active_.reset();
        return true;
    }

    std::optional<private_lookup::Route> collect_retired(std::uint64_t exact_incarnation) {
        require_owner();
        if (!retired_ || retired_->http.incarnation()!=exact_incarnation) return {};
        auto receipt=retired_->http.take_physical_tail();
        // Sample only *the old owner*, never use the total shared count
        // as an old-route receipt (a new job may already be live).
        const bool still_physical=retired_->http.relay_.physical_debt();
        if (!receipt && !still_physical) receipt=retired_->http.take_physical_tail();
        if (receipt && receipt->process!=exact_incarnation)
            throw std::logic_error("physical completion escaped its verified process incarnation");
        // Shared responder tokens may still retain the object. Keep the
        // one retirement lane reserved until those users actually leave.
        if (!still_physical && retired_.use_count()==1) retired_.reset();
        return receipt;
    }

    Snapshot snapshot() const {
        require_owner();
        const auto limits=physical_capacity_->snapshot();
        constexpr auto blocking=static_cast<std::size_t>(nvm::RetainedResource::BlockingOperations);
        constexpr auto provider=static_cast<std::size_t>(nvm::RetainedResource::ProviderHandles);
        const auto host=host_capacity_.snapshot();
        return {active_ ? std::optional(active_->http.incarnation()) : std::nullopt,
                retired_ ? std::optional(retired_->http.incarnation()) : std::nullopt,
                limits.reserved[blocking],limits.retained[blocking],limits.retained[provider],
                host.retained[process_index],host.retained[executor_index],host.retained[wake_fd_index],policy_.host_owners,
                host.reserved[process_index],host.reserved[executor_index],host.reserved[wake_fd_index]};
    }

private:
    friend class private_lookup::OwnerProbe;
    using Relay=ReviewedLookupHttp::Relay;
    using Factory=private_lookup::Owner (*)(std::uint64_t,std::string,std::string_view);
    ReviewedLookupSupervisor(worker::PreparedMuxImage image,std::string catalog,std::string approved_pin,
                             Factory factory,Policy policy={2,Role::EscrowCapacity})
        : image_(std::move(image)),catalog_(std::move(catalog)),approved_pin_(std::move(approved_pin)),factory_(factory),
          policy_(checked(policy)),host_capacity_(host_limits(policy_)),
          physical_capacity_(std::make_shared<const nvm::ResourceBudget>(one_physical_ticket())) {}

    // This is a separate domain counting the exact provisioned private
    // process, native executor and eventfd units. It is not the app's task
    // quota, a /proc census, or the physical job-budget domain below.
    static constexpr auto process_index=static_cast<std::size_t>(nvm::RetainedResource::Tasks);
    static constexpr auto executor_index=static_cast<std::size_t>(nvm::RetainedResource::BlockingOperations);
    static constexpr auto wake_fd_index=static_cast<std::size_t>(nvm::RetainedResource::ProviderHandles);
    static Policy checked(Policy policy) {
        if (policy.host_owners<1 || policy.host_owners>2 ||
            (policy.role!=Role::EscrowCapacity && policy.role!=Role::BoundedWall))
            throw std::invalid_argument("unsupported private lookup host obligation policy");
        return policy;
    }
    static nvm::ResourceAmounts host_limits(Policy policy) {
        nvm::ResourceAmounts upper{};
        upper[process_index]=1;
        upper[executor_index]=upper[wake_fd_index]=policy.host_owners;
        return upper;
    }
    static nvm::ResourceAmounts process_charge() {
        nvm::ResourceAmounts units{};
        units[process_index]=1;
        return units;
    }
    static nvm::ResourceAmounts infrastructure_charge() {
        nvm::ResourceAmounts units{};
        units[executor_index]=units[wake_fd_index]=1;
        return units;
    }

    struct Generation {
        using Lease=nvm::ResourceBudget::Lease;
        Generation(Lease infrastructure_,Lease process_,const worker::PreparedMuxImage& image,
                   const std::string& catalog,const std::string& approved_pin,Clock::time_point ready_by,
                   Factory factory,ReviewedLookupHttp::Relay::Mode mode,private_lookup::Owner::PhysicalBudget capacity)
            : infrastructure(std::move(infrastructure_)),process(std::move(process_)),
              http(image,catalog,approved_pin,ready_by,factory,mode,std::move(capacity)) {}
        // Declaration order ensures all FDs close and the SQLite executor
        // joins before these resource permits can be repaid.
        Lease infrastructure;
        std::optional<Lease> process;
        ReviewedLookupHttp http;
    };

    static bool child_not_exited(pid_t pid) {
        // Only our exact current child and only on its reap owner.
        // Unknown custody and waitable exit are not readiness; WNOWAIT
        // deliberately leaves physical process retirement to the relay.
        siginfo_t info{};
        const int observed=::waitid(P_PID,static_cast<id_t>(pid),&info,WEXITED|WNOHANG|WNOWAIT);
        return observed==0 && info.si_pid==0;
    }

    static bool channel_not_lost(int descriptor) {
        if (descriptor<0) return false;
        pollfd ready{descriptor,0,0};
        return ::poll(&ready,1,0)>=0 && !(ready.revents&(POLLHUP|POLLERR|POLLNVAL));
    }

    Status detail_status(ReviewedLookupHttp& http) const {
        using namespace std::chrono_literals;
        Relay& relay=http.relay_;
        std::lock_guard lock(http.mutex_);
        const auto host=http.gate_.snapshot();
        Status observed;
        observed.incarnation=http.incarnation();
        observed.transports=host.transports;
        observed.requests=host.requests;
        observed.physical_debt=relay.physical_debt();
        const auto pid=http.pid();
        if (pid>0) observed.pid=pid; // May still require exact reap.
        if (!active_->process || http.failed_ || relay.failed_ || relay.reaped_ || pid<=0 ||
            !child_not_exited(pid) || !channel_not_lost(relay.socket_.descriptor()))
            return observed;
        const auto admissions=relay.admission_snapshot();
        const auto used=admissions.anchors_committed+admissions.reserved;
        observed.anchors_remaining=used<relay.bank_.size() ? relay.bank_.size()-used : 0;
        if (host.draining || !http.accepting_) observed.readiness=Readiness::Draining;
        else if (http.credit_exchange_) observed.readiness=Readiness::Renewing;
        else if (Clock::now()>=relay.cap_-100ms) return observed;
        else if (!observed.anchors_remaining || host.transports==http.posts_.size() || host.requests==http.posts_.size() ||
                 std::ranges::all_of(http.posts_,[](const auto& post){return static_cast<bool>(post);}))
            observed.readiness=Readiness::Saturated;
        else observed.readiness=Readiness::Ready;
        return observed;
    }

    static nvm::ResourceAmounts one_physical_ticket() {
        nvm::ResourceAmounts upper{};
        upper[static_cast<std::size_t>(nvm::RetainedResource::BlockingOperations)]=1;
        upper[static_cast<std::size_t>(nvm::RetainedResource::ProviderHandles)]=1;
        return upper;
    }
    void require_owner() const {
        if (owner_!=std::this_thread::get_id()) throw std::logic_error("lookup supervisor used off reactor");
    }
    const std::thread::id owner_=std::this_thread::get_id();
    worker::PreparedMuxImage image_;
    const std::string catalog_,approved_pin_;
    const Factory factory_;
    const Policy policy_;
    const nvm::ResourceBudget host_capacity_;
    const private_lookup::Owner::PhysicalBudget physical_capacity_;
    std::shared_ptr<Generation> active_,retired_;
};

} // namespace neura::server
#endif
