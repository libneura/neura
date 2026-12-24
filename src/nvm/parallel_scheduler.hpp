#pragma once

#include "nvm/machine.hpp"
#include "nvm/parallel_trace_v5.hpp"
#include "nvm/resource_budget.hpp"
#include "nvm/scheduler_config.hpp"

#include <memory>
#include <span>
#include <string>
#include <string_view>

namespace neura::nvm {

#ifndef NEURA_WASM_RUNTIME

class ParallelScheduler {
public:
    ParallelScheduler(const nvr::Image& image,
                      const Bindings& bindings,
                      std::span<const std::string> arguments,
                      RunLimits limits = {},
                      TaskClock* clock = nullptr);

    ~ParallelScheduler();

    ParallelScheduler(const ParallelScheduler&) = delete;
    ParallelScheduler& operator=(const ParallelScheduler&) = delete;

    // Runs the NVR image across configured multicore workers until completion,
    // trap, deadlock, resource limit exhaustion, or host process exit.
    RunResult run();

    // Renders live tasks snapshot in Text or JSON format.
    std::string dump_tasks(TaskDumpFormat format = TaskDumpFormat::Text) const;

    SchedulerMetricsSnapshot metrics_snapshot() const noexcept;
    std::string prometheus_metrics(std::string_view prefix = "neura_nvm_") const;

    // Tests only, before run(): Execution::debug_fill_kernel_buffers for
    // every worker's buffers.
    void debug_fill_kernel_buffers(std::uint8_t fill, std::size_t bytes);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Executes an image on the genuine multicore ParallelScheduler.
RunResult run_parallel(const nvr::Image& image,
                       const Bindings& bindings,
                       std::span<const std::string> arguments,
                       RunLimits limits = {},
                       TaskClock* clock = nullptr);

#else

inline RunResult run_parallel(const nvr::Image&,
                              const Bindings&,
                              std::span<const std::string>,
                              RunLimits = {},
                              TaskClock* = nullptr) {
    throw std::invalid_argument("SchedulerMode::Parallel is not supported in NEURA_WASM_RUNTIME");
}

#endif // NEURA_WASM_RUNTIME

} // namespace neura::nvm
