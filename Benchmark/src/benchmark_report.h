#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iosfwd>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace nids_bench {

enum class Operation { Put, Get, ExistsNative, ExistsPerKey };

struct Options {
    Operation operation = Operation::Put;
    std::string config;
    std::string endpoint;
    std::string deploymentLabel;
    std::filesystem::path output;
    uint32_t device = 0;
    bool allDevices = false;
    std::optional<size_t> workers;
    std::filesystem::path workerGroup;
    std::optional<uint32_t> kvnsid;
    std::vector<size_t> batchSizes{16};
    std::vector<size_t> regionBytes{131072, 131072};
    size_t inflight = 1;
    size_t layers = 4;
    size_t repeats = 3;
    size_t warmupPutBatches = 1;
    size_t maxPutBatches = 4;
    size_t keyBytes = 10;
    double warmupSeconds = 10;
    double durationSeconds = 30;
    double hitRatio = 0.5;
    uint64_t seed = 42;
    bool blockWait = true;
    bool cleanup = false;
};

struct Sample {
    size_t batch = 0;
    size_t slot = 0;
    uint64_t firstTask = 0;
    uint64_t startNs = 0;
    uint64_t latencyNs = 0;
    uint64_t submitNs = 0;
    uint64_t waitNs = 0;
    uint64_t sdkCalls = 0;
    uint64_t requestEntries = 0;
    size_t keys = 0;
    size_t expectedHits = 0;
    size_t prefixHits = 0;
    std::optional<uint64_t> observedPrefixHits;
    std::string error;
    bool timeout = false;
    bool existsMismatch = false;
};

struct Window {
    std::vector<Sample> samples;
    double seconds = 0;
};

struct WindowStats {
    size_t batches = 0;
    uint64_t successfulKeys = 0;
    uint64_t sdkCalls = 0;
    uint64_t requestEntries = 0;
    uint64_t expectedHits = 0;
    size_t timeouts = 0;
    size_t existsMismatches = 0;
    std::vector<uint64_t> latencies;
};

struct WorkerResult {
    double seconds = 0;
    bool verified = false;
    WindowStats stats;
};

Options ParseOptions(int argc, char** argv);
void PrintUsage(std::ostream& out);
void PrintRunOptions(const Options& options, const std::vector<uint32_t>& devices);
const char* OperationName(Operation operation);
void WriteSample(std::ostream& out, const Sample& sample, const char* phase);
WindowStats Summarize(const Window& window);
void MergeStats(WindowStats& totals, WindowStats&& worker);
void WriteWorkerResult(const std::filesystem::path& path, const WorkerResult& result);
WorkerResult ReadWorkerResult(const std::filesystem::path& path);
void WriteSummary(const std::filesystem::path& path, const Options& options,
                  size_t batchSize, size_t repeat, size_t objectBytes, const WorkerResult& result,
                  const std::string& error, uint64_t measurementStartNs = 0,
                  const std::vector<uint32_t>& devices = {});
std::string JsonString(std::string_view value);

}  // namespace nids_bench
