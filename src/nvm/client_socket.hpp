#pragma once

#include "provider_internal.hpp"
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>

namespace neura::nvm::provider::client_socket {
using Clock = std::chrono::steady_clock;
using AddressFilter = std::function<bool(std::string_view)>;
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
    const std::uint64_t owner_;
    std::mutex mutex_;
    std::function<void()> wake_;
};

// Nonblocking connect and bounded shared DNS worker. Cancellation never transfers
// a socket to another owner: the calling worker closes it.
// With allowed_address, each candidate address (numeric text) is checked before
// its connect attempt; when every candidate is refused the error is
// permission_denied.
NativeSocket connect(const std::string& host, std::int32_t port, Clock::time_point deadline,
                     std::uint32_t& error, Cancellation* cancellation = nullptr,
                     const AddressFilter& allowed_address = {});
// With a cancellation, the socket is a connection of the calling thread alone:
// a cancelled wait shuts it down.
int wait(NativeSocket descriptor, short events, Clock::time_point deadline,
         std::uint32_t& error, Cancellation* cancellation = nullptr);
} // namespace neura::nvm::provider::client_socket
