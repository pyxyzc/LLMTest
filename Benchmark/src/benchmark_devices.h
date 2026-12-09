#pragma once

#include <chrono>
#include <optional>

#include "benchmark_report.h"

namespace nids_bench {

int RunAllDevices(int argc, char** argv, const Options& options);

std::optional<std::chrono::steady_clock::time_point> BeginMeasurement(
    const Options& options, size_t batch, size_t repeat);
void EndMeasurement(const Options& options, size_t batch, size_t repeat);
void PublishWorkerResult(const Options& options, size_t batch, size_t repeat,
                         const WorkerResult& result);

}  // namespace nids_bench
