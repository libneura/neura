#pragma once

#include "server/prepared_scoped_worker.hpp"
#include "prepared_scoped_permits.hpp"

namespace neura::testing {
namespace scoped_wire = server::scoped_wire;

struct DiagnosticScopedPermits : PreparedScopedPermits {
    using PreparedScopedPermits::PreparedScopedPermits;
    using Held = std::optional<server::ScopedAppRegistry::Receipt>;
    static constexpr bool diagnostic = true;
};

using PreparedScopedWorker = server::detail::PreparedScopedWorker<DiagnosticScopedPermits>;
} // namespace neura::testing
