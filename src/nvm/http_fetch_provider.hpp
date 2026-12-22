#pragma once
#include "provider_internal.hpp"
#include <string_view>
namespace neura::nvm::provider {
// The exchanges a run starts are kept in its `tables`: at most 16 at once.
void add_http_fetch_services(const OverlapAdder& add, StandardServices::Tables& tables,
                             const Capabilities& capabilities);
// Cancels and joins the run's exchanges. Requires tables.fetch_jobs.
void close_fetches(StandardServices::Tables& tables);
// Cancels the run's exchanges, if any, without waiting for their threads.
void leave_fetches(StandardServices::Tables& tables);
// Whether text is an origin an http_client grant can list: http or https,
// a DNS name or IP literal, an optional port, and no path beyond "/".
bool valid_http_client_origin(std::string_view text);
}
