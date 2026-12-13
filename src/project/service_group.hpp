#pragma once

#include <optional>
#include <string>
#include <string_view>

namespace neura::project {

// The capability group of a host service, or nullopt for the groups every
// target has (console, clock, entropy, process exit). "" marks a service no
// group of this release grants to a target of this kind.
inline std::optional<std::string> service_group(std::string_view name) {
    const auto starts = [&](std::string_view prefix) { return name.starts_with(prefix); };
    if (starts("neura.console.") || starts("neura.clock.") || name == "neura.entropy.fill" || name == "neura.process.exit")
        return std::nullopt;
    if (starts("neura.ui.") || starts("neura.history.")) return "ui";
    if (name == "neura.http.fetch") return "http_client";
    // HPACK is a native codec with no external capability. A browser target
    // cannot import it because the browser runtime does not provide it.
    if (starts("neura.http.hpack.")) return "";
    if (name == "neura.bridge.call") return "bridge";
    if (starts("neura.sql.")) return "sql";
    if (starts("neura.app.")) return "app";
    if (starts("neura.http.")) return "http_server";
    if (starts("neura.desktop.")) return "desktop";
    if (starts("neura.fs.")) return "fs";
    if (starts("neura.net.") || starts("neura.tls.")) return "net";
    if (starts("neura.env.")) return "env";
    return "";
}


} // namespace neura::project
