#pragma once

#include "nvr/image.hpp"

#include <cstdint>
#include <type_traits>

namespace neura::nvm {

// A receive or selected join publishes one value to the receiving
// task. Take consumes it once. Native code shares this record with
// the scheduler, including its readiness bit for root tracing.
struct TaskReceipt {
    std::uint64_t value = 0;
    std::uint32_t type = nvr::absent;
    bool ready = false;
    bool operator==(const TaskReceipt&) const = default;
};
static_assert(std::is_standard_layout_v<TaskReceipt>);

} // namespace neura::nvm
