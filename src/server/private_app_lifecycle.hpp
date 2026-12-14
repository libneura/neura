#pragma once

#ifdef __linux__
#include "server/connection_lifecycle.hpp"
#include "server/http_listener.hpp"
#include "server/prepared_mux_worker.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string_view>

namespace neura::server {

enum class PrivateAppInitialization { ColdRequestVm, RetainedRoot };

// These are the two predeclared operator envelopes already supported by
// the noninstalled loopback runners. The chosen compile-time policy fixes
// the authenticated child role and initialization behavior; no string from
// an image, manifest or HTTP request can choose another worker/provider.
// CPU/RSS and independent OS security require separate operator controls.
template<PrivateAppInitialization Initialization>
struct PrivateAppLifecycle {
    static_assert(Initialization==PrivateAppInitialization::ColdRequestVm ||
                  Initialization==PrivateAppInitialization::RetainedRoot);
    static constexpr bool retained=Initialization==PrivateAppInitialization::RetainedRoot;
    static constexpr std::string_view role=retained ? worker::PreparedMuxProcess::leased_scoped_duplex_role :
                                                      worker::PreparedMuxProcess::credited_ingress_role;
    static constexpr std::string_view initialization=retained ? "retained-root" : "cold-request-vm";
    static constexpr std::string_view loopback="127.0.0.1";
    static constexpr std::size_t connections=retained ? 8 : 4;
    static constexpr std::size_t requests=2, body_bytes=256, http_response_buffer=512;
    static constexpr auto normal_lifetime=std::chrono::seconds(retained ? 30 : 4);
    static constexpr auto drain_window=std::chrono::milliseconds(retained ? 1300 : 700);
    using Admission=ConnectionLifecycle<connections,requests>;

    struct Pin {
        worker::ImageDigest digest{};
        bool explicit_record=false;
    };

    static Pin parse_pin(std::string_view manifest) {
        Pin pin;
        pin.explicit_record=manifest.size()!=64;
        if (pin.explicit_record) {
            const auto field=[&](std::string_view exact) {
                if (!manifest.starts_with(exact) || manifest.size()<=exact.size() ||
                    manifest[exact.size()]!='/') return false;
                manifest.remove_prefix(exact.size()+1);
                return true;
            };
            if (!field("v1") || !field(role) || !field(initialization))
                throw std::invalid_argument(retained ? "unsupported trusted retained App manifest" :
                                                       "unsupported trusted credited App manifest");
        }
        if (manifest.size()!=64) return bad_pin();
        for (std::size_t i=0;i<pin.digest.size();++i) {
            const auto upper=nibble(manifest[2*i]), lower=nibble(manifest[2*i+1]);
            if (!upper || !lower) return bad_pin();
            pin.digest[i]=static_cast<std::uint8_t>(*upper*16+*lower);
        }
        return pin;
    }

    // This sample is supplementary: it is accepted only after each typed
    // backend's credentialed Ready/bootstrap and before opening a listener.
    // A cold worker has no replacement generation. A retained App starts
    // at its controller's first generation and already owns two parked VM
    // Receive scopes; those idle scopes are not HTTP requests or writers.
    struct InitialCustody {
        pid_t child;
        std::optional<std::uint64_t> generation;
        std::size_t request_owners, retained_work, assignments;
    };
    static bool ready_to_bind(const InitialCustody& receipt) {
        return receipt.child>0 && !receipt.request_owners && !receipt.retained_work && !receipt.assignments &&
               (retained ? receipt.generation==1 : !receipt.generation);
    }

    static http::ListenerLimits listener_limits() {
        using namespace std::chrono_literals;
        http::ListenerLimits limits;
        limits.connections=connections;
        limits.http.http2={false,false,1};
        limits.http.head_timeout=1200ms;
        limits.http.request_timeout=1700ms;
        limits.http.body_idle_timeout=1200ms;
        limits.http.min_body_rate=0;
        limits.http.request={1024,body_bytes};
        limits.http.response_bytes=http_response_buffer;
        return limits;
    }

    static bool eligible(const http::AcceptedConnection& connection) {
        return !connection.secure() && connection.peer_address()==loopback;
    }

private:
    static std::optional<unsigned> nibble(char c) {
        if (c>='0' && c<='9') return unsigned(c-'0');
        if (c>='a' && c<='f') return unsigned(c-'a')+10;
        // Preserve the retained runner's existing hex compatibility.
        if (retained && c>='A' && c<='F') return unsigned(c-'A')+10;
        return {};
    }
    [[noreturn]] static Pin bad_pin() {
        throw std::invalid_argument(retained ? "invalid image pin: expected reviewed SHA-256" :
                                               "expected trusted image SHA-256");
    }
};

using ColdPrivateApp=PrivateAppLifecycle<PrivateAppInitialization::ColdRequestVm>;
using RetainedPrivateApp=PrivateAppLifecycle<PrivateAppInitialization::RetainedRoot>;

} // namespace neura::server
#endif
