#pragma once

#include "platform/self.hpp"
#include "provider_internal.hpp"
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>

struct addrinfo;

namespace neura::nvm::provider::client_socket {
using Clock = std::chrono::steady_clock;
// Whether an address may be connected to: AF_INET with its 4 bytes or AF_INET6
// with its 16, in network order. A zone index is not part of it.
using AddressFilter = std::function<bool(int family, const unsigned char* bytes)>;
std::uint32_t error_code(int error);

// Asks the thread that connects or exchanges to stop. A wait under way ends at
// once; elsewhere the thread asks requested() before its next step.
class Cancellation {
  public:
    // For the time a wait lasts, `wake` ends it. It runs on the thread that
    // cancels, which may hold no lock that `wake` takes.
    class Wait {
        Cancellation* cancellation_;

      public:
        Wait(Cancellation* cancellation, std::function<void()> wake);
        ~Wait();
        Wait(const Wait&) = delete;
        Wait& operator=(const Wait&) = delete;
    };

    Cancellation();
    bool requested() const noexcept { return requested_.load(); }
    void request();

  private:
    std::atomic<bool> requested_{false};
    const platform::process_id owner_;
    std::mutex mutex_;
    std::function<void()> wake_;
};

// The addresses of `localhost` or of a numeric host; empty for a name. It
// connects to nothing: only Candidates does, which takes the filter with it.
class NumericHost {
  public:
    NumericHost() noexcept;
    NumericHost(const std::string& host, std::int32_t port);
    NumericHost(NumericHost&&) noexcept;
    NumericHost& operator=(NumericHost&&) noexcept;
    ~NumericHost();

    explicit operator bool() const { return addresses_ != nullptr; }
    // Whether it has the addresses of this very host and port.
    bool is_of(const std::string& host, std::int32_t port) const;

  private:
    friend class Candidates;
    // The addresses point at each other, so they stay where they were made.
    struct Addresses;
    std::unique_ptr<const Addresses> addresses_;
};

// Connects to the addresses of one host in their order, one step at a time and
// without waiting. With allowed_address, each address is checked before its
// attempt; an empty one allows every address.
class Candidates {
  public:
    // Waiting: call settle() once descriptor() can be written to.
    enum class Step { Connected, Waiting, Failed };

    // The addresses of a numeric host, or none before resolved().
    Candidates(AddressFilter allowed_address, NumericHost numeric);
    ~Candidates();
    Candidates(const Candidates&) = delete;
    Candidates& operator=(const Candidates&) = delete;

    // The addresses of a name. They must outlive the attempts.
    void resolved(const addrinfo* addresses);

    // Another address to attempt.
    bool more() const { return next_ != nullptr; }
    Step attempt();
    Step settle();
    // Gives the attempt up. After timed_out or cancelled none is left.
    Step failed(std::uint32_t error);
    NativeSocket descriptor() const { return descriptor_; }
    // The connected socket, which the caller closes.
    NativeSocket release();
    void close();
    // Why no address connected. When every one was refused by allowed_address
    // it is permission_denied.
    std::uint32_t error() const;

  private:
    AddressFilter allowed_address_;
    NumericHost numeric_;
    const addrinfo* next_ = nullptr;
    NativeSocket descriptor_ = invalid_native_socket;
    std::uint32_t error_ = host_error::connection_refused;
    bool rejected_address_ = false, allowed_candidate_ = false, attempted_ = false;
};

// Nonblocking connect and bounded shared DNS worker. Cancellation never transfers
// a socket to another owner: the calling worker closes it.
// With allowed_address, each candidate address is checked before its connect
// attempt; when every candidate is refused the error is
// permission_denied.
NativeSocket connect(const std::string& host, std::int32_t port, Clock::time_point deadline,
                     std::uint32_t& error, Cancellation* cancellation = nullptr,
                     const AddressFilter& allowed_address = {});
// With a cancellation, the socket is a connection of the calling thread alone:
// a cancelled wait shuts it down.
int wait(NativeSocket descriptor, short events, Clock::time_point deadline,
         std::uint32_t& error, Cancellation* cancellation = nullptr);
} // namespace neura::nvm::provider::client_socket
