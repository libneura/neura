#pragma once

// The calls a request worker makes over its channel, other than SQL
// (sql_channel.hpp): operation 1, a configuration lookup, and operation 3,
// an application metric (docs/design/Backend030.md, "Message bodies"). The
// worker encodes them with the *_call_arguments functions; the host answers
// every Call with answer_call or, for operation 2, SqlHost::answer. A worker
// is the less trusted side, so the host checks each length before using it,
// keeps the metric table bounded, and answers a body it cannot decode with
// invalid_input.
//
// Call body: uint32 call identifier, uint32 operation, then
//   1: uint32 key length and the key;
//   3: uint32 kind (1 counter, 2 gauge), int64 value, uint32 name length and
//      the name.
// Return body: uint32 call identifier, uint32 error code, then for operation
// 1 (and any body that is not operation 3) uint8 found, uint32 value length
// and the value. All integers are little-endian.

#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace neura::server::worker {

inline constexpr std::uint32_t config_call_operation = 1;
inline constexpr std::uint32_t metric_call_operation = 3;
inline constexpr std::size_t max_application_metrics = 1024;

// The arguments after the call identifier and operation.
std::vector<std::uint8_t> config_call_arguments(std::string_view key);
std::vector<std::uint8_t> metric_call_arguments(std::uint32_t kind, std::int64_t value, std::string_view name);

struct ApplicationMetric {
    std::uint32_t kind = 0; // 1 counter, 2 gauge
    std::int64_t value = 0;
};
using MetricTable = std::map<std::string, ApplicationMetric, std::less<>>;

// The host's value for a configuration key, or nothing. Never asked for a
// key that starts with "sql.": SQL settings and passwords stay in the host.
using ConfigLookup = std::function<std::optional<std::string>(const std::string& key)>;

// The Return body for a Call body that is not an SQL call. A metric updates
// `metrics` under `metrics_mutex`; the table never holds more than
// max_application_metrics names, and a counter saturates at the largest
// int64.
std::vector<std::uint8_t> answer_call(std::span<const std::uint8_t> body, const ConfigLookup& lookup,
                                      MetricTable& metrics, std::mutex& metrics_mutex);

} // namespace neura::server::worker
