#include "benchmark_report.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <numeric>
#include <ostream>
#include <sstream>
#include <stdexcept>
#include <utility>

namespace nids_bench {
namespace {

constexpr uint64_t kIoAlignment = 512;
constexpr uint64_t kObjectByteLimit = uint64_t{1} << 32;
constexpr double kNsPerMs = 1'000'000.0;
constexpr double kBytesPerGiB = 1'073'741'824.0;

std::invalid_argument Invalid(std::string_view option, std::string_view reason)
{
    return std::invalid_argument(std::string(option) + " " + std::string(reason));
}

template <typename T>
T ParseUnsigned(std::string_view option, std::string_view value, T minimum = 0)
{
    T result = 0;
    const char* end = value.data() + value.size();
    const auto parsed = std::from_chars(value.data(), end, result);
    if (parsed.ec != std::errc{} || parsed.ptr != end || result < minimum) {
        throw Invalid(option, minimum == 0 ? "requires an unsigned integer" :
                                             "requires a positive integer");
    }
    return result;
}

double ParseNumber(std::string_view option, std::string_view value)
{
    size_t consumed = 0;
    double result = 0;
    try {
        result = std::stod(std::string(value), &consumed);
    } catch (const std::logic_error&) {
        throw Invalid(option, "requires a finite number");
    }
    if (consumed != value.size() || !std::isfinite(result)) {
        throw Invalid(option, "requires a finite number");
    }
    return result;
}

std::vector<size_t> ParseSizes(std::string_view option, std::string_view value)
{
    std::vector<size_t> sizes;
    for (;;) {
        const size_t comma = value.find(',');
        sizes.push_back(ParseUnsigned<size_t>(option, value.substr(0, comma), 1));
        if (comma == std::string_view::npos) {
            return sizes;
        }
        value.remove_prefix(comma + 1);
    }
}

Operation ParseOperation(std::string_view value)
{
    for (Operation op : {Operation::Put, Operation::Get, Operation::ExistsNative,
                         Operation::ExistsPerKey}) {
        if (value == OperationName(op)) {
            return op;
        }
    }
    throw Invalid("--operation", "must be put, get, exists-native, or exists-per-key");
}

bool IsExists(Operation op)
{
    return op == Operation::ExistsNative || op == Operation::ExistsPerKey;
}

std::string ConfigPathFromEnvironment(const char* name, std::string fallback)
{
    const char* value = std::getenv(name);
    return value != nullptr && *value != '\0' ? std::string(value) : std::move(fallback);
}

void ValidateSizes(const Options& options)
{
    if (options.regionBytes.size() > 2) {
        throw Invalid("--region-bytes", "requires one or two region sizes");
    }
    uint64_t layerBytes = 0;
    for (size_t region : options.regionBytes) {
        if (region % kIoAlignment != 0) {
            throw Invalid("--region-bytes", "requires 512-byte alignment");
        }
        if (region > kObjectByteLimit - layerBytes) {
            throw Invalid("--region-bytes", "exceeds the 32-bit storage offset range");
        }
        layerBytes += region;
    }
    if (options.layers > kObjectByteLimit / layerBytes) {
        throw Invalid("--layers", "makes the object exceed the 32-bit storage offset range");
    }
    const size_t maxBatch = *std::max_element(options.batchSizes.begin(), options.batchSizes.end());
    if (maxBatch > std::numeric_limits<uint32_t>::max()) {
        throw Invalid("--batch-size", "exceeds the 32-bit request entry range");
    }
    const uint64_t objectBytes = layerBytes * options.layers;
    const size_t maxSlots = std::numeric_limits<size_t>::max() / objectBytes;
    if (maxBatch > maxSlots / options.inflight) {
        throw Invalid("--batch-size and --inflight-batches", "overflow the local buffer size");
    }
}

void WritePercentile(std::ostream& out, const std::vector<uint64_t>& sorted, size_t percent,
                     const char* empty = "null")
{
    if (sorted.empty()) {
        out << empty;
        return;
    }
    const size_t rank = sorted.size() / 100 * percent + (sorted.size() % 100 * percent + 99) / 100;
    out << static_cast<double>(sorted[rank - 1]) / kNsPerMs;
}

template <typename T>
void WriteList(std::ostream& out, const std::vector<T>& values)
{
    out << '[';
    for (size_t i = 0; i < values.size(); ++i) {
        if (i != 0) {
            out << ", ";
        }
        out << values[i];
    }
    out << ']';
}

const char* JsonBool(bool value)
{
    return value ? "true" : "false";
}

}  // namespace

const char* OperationName(Operation operation)
{
    switch (operation) {
        case Operation::Put: return "put";
        case Operation::Get: return "get";
        case Operation::ExistsNative: return "exists-native";
        case Operation::ExistsPerKey: return "exists-per-key";
    }
    throw std::logic_error("unknown benchmark operation");
}

void PrintUsage(std::ostream& out)
{
    out << "Usage: nids_kv_benchmark [--backend nids] --operation OP --output DIRECTORY [OPTIONS]\n"
        << "\n"
        << "Operations: put, get, exists-native (prefix), exists-per-key\n"
        << "  --config PATH            Client config (RDMA_KV_CONFIG or ./rdma_example.cfg)\n"
        << "  --endpoint PATH          Endpoint config (RDMA_KV_ENDPOINT_CONFIG or rdma_endpoint.cfg beside Client config)\n"
        << "  --deployment-label TEXT  Deployment metadata for the report (optional)\n"
        << "  --device ID|all_devices  Ascend logical device (default 0) or all configured devices\n"
        << "  --workers N              Use the first N configured devices in all_devices mode\n"
        << "  --kvnsid ID              Override the 32-bit KV namespace\n"
        << "  --batch-size N[,N...]    Logical keys per batch (default 16)\n"
        << "  --inflight-batches N     Concurrent logical batches (default 1, EXISTS requires 1)\n"
        << "  --layers N               Number of registered layers (default 4)\n"
        << "  --region-bytes N[,N]     Bytes per K/V block in one layer (default 131072,131072)\n"
        << "  --key-bytes 8|10         Key width supported by the peer (default 10)\n"
        << "  --warmup-seconds SEC     Warmup duration (default 10)\n"
        << "  --duration-seconds SEC   Measured duration (default 30)\n"
        << "  --repeats N              Repeats per batch size (default 3)\n"
        << "  --warmup-put-batches N   Warmup PUT batch limit (default 1)\n"
        << "  --max-put-batches N      Measured PUT batch limit (default 4)\n"
        << "  --exists-hit-ratio R     EXISTS fixture hit ratio in [0,1] (default 0.5)\n"
        << "  --seed N                 Seed for payload and request ordering (default 42)\n"
        << "  --wait-mode block|noblock  Device or Host polling (default block)\n"
        << "  --cleanup                Delete keys written by this run after verification\n"
        << "  --help                   Show this usage\n";
}

void PrintRunOptions(const Options& options, const std::vector<uint32_t>& devices)
{
    const uint64_t layerBytes = std::accumulate(options.regionBytes.begin(),
                                               options.regionBytes.end(), uint64_t{0});
    std::ostringstream out;
    out << "[config] operation=" << OperationName(options.operation)
        << " backend=nids deployment=" << JsonString(options.deploymentLabel) << " devices=";
    WriteList(out, devices);
    out << " workers=" << devices.size() << '\n'
        << "[config] client_config=" << JsonString(options.config)
        << " endpoint_config=" << JsonString(options.endpoint)
        << " output=" << JsonString(options.output.string()) << '\n'
        << "[config] batch_sizes=";
    WriteList(out, options.batchSizes);
    out << " inflight_per_device=" << options.inflight
        << " layers=" << options.layers << " region_bytes=";
    WriteList(out, options.regionBytes);
    out << " object_bytes=" << layerBytes * options.layers << " key_bytes=" << options.keyBytes << '\n'
        << "[config] warmup_s=" << options.warmupSeconds << " duration_s=" << options.durationSeconds
        << " repeats=" << options.repeats << " wait_mode=" << (options.blockWait ? "block" : "noblock")
        << " seed=" << options.seed << " cleanup=" << JsonBool(options.cleanup);
    if (options.kvnsid) {
        out << " kvnsid_override=" << *options.kvnsid;
    }
    if (options.operation == Operation::Put) {
        out << " warmup_put_batches=" << options.warmupPutBatches
            << " max_put_batches=" << options.maxPutBatches;
    }
    if (IsExists(options.operation)) {
        out << " exists_hit_ratio=" << options.hitRatio;
    }
    std::cout << out.str() << '\n' << std::flush;
}

Options ParseOptions(int argc, char** argv)
{
    Options options;
    bool haveOperation = false;
    for (int index = 1; index < argc; ++index) {
        const std::string_view option = argv[index];
        if (option == "--cleanup") {
            options.cleanup = true;
            continue;
        }
        if (index + 1 == argc || std::string_view(argv[index + 1]).substr(0, 2) == "--") {
            throw Invalid(option, "requires a value");
        }
        const std::string_view value = argv[++index];
        if (option == "--backend") {
            if (value != "nids") throw Invalid(option, "must be nids");
        } else if (option == "--operation") {
            options.operation = ParseOperation(value);
            haveOperation = true;
        } else if (option == "--config") {
            if (value.empty()) throw Invalid(option, "requires a nonempty path");
            options.config = value;
        } else if (option == "--endpoint") {
            if (value.empty()) throw Invalid(option, "requires a nonempty path");
            options.endpoint = value;
        } else if (option == "--deployment-label") {
            options.deploymentLabel = value;
        } else if (option == "--output") {
            options.output = value;
        } else if (option == "--device") {
            options.allDevices = value == "all_devices";
            if (!options.allDevices) {
                options.device = ParseUnsigned<uint32_t>(option, value);
                if (options.device > static_cast<uint32_t>(std::numeric_limits<int32_t>::max())) {
                    throw Invalid(option, "exceeds the logical device ID range");
                }
            }
        } else if (option == "--workers") {
            options.workers = ParseUnsigned<size_t>(option, value, 1);
        } else if (option == "--worker-group") {
            options.workerGroup = value;
        } else if (option == "--kvnsid") {
            options.kvnsid = ParseUnsigned<uint32_t>(option, value);
        } else if (option == "--batch-size") {
            options.batchSizes.clear();
            for (size_t size : ParseSizes(option, value)) {
                if (std::find(options.batchSizes.begin(), options.batchSizes.end(), size) ==
                    options.batchSizes.end()) {
                    options.batchSizes.push_back(size);
                }
            }
        } else if (option == "--region-bytes") {
            options.regionBytes = ParseSizes(option, value);
        } else if (option == "--inflight-batches") {
            options.inflight = ParseUnsigned<size_t>(option, value, 1);
        } else if (option == "--layers") {
            options.layers = ParseUnsigned<size_t>(option, value, 1);
        } else if (option == "--repeats") {
            options.repeats = ParseUnsigned<size_t>(option, value, 1);
        } else if (option == "--warmup-put-batches") {
            options.warmupPutBatches = ParseUnsigned<size_t>(option, value);
        } else if (option == "--max-put-batches") {
            options.maxPutBatches = ParseUnsigned<size_t>(option, value, 1);
        } else if (option == "--key-bytes") {
            options.keyBytes = ParseUnsigned<size_t>(option, value);
            if (options.keyBytes != 8 && options.keyBytes != 10) {
                throw Invalid(option, "must be 8 or 10");
            }
        } else if (option == "--warmup-seconds") {
            options.warmupSeconds = ParseNumber(option, value);
            if (options.warmupSeconds < 0) {
                throw Invalid(option, "must be nonnegative");
            }
        } else if (option == "--duration-seconds") {
            options.durationSeconds = ParseNumber(option, value);
            if (options.durationSeconds <= 0) {
                throw Invalid(option, "must be positive");
            }
        } else if (option == "--exists-hit-ratio") {
            options.hitRatio = ParseNumber(option, value);
            if (options.hitRatio < 0 || options.hitRatio > 1) {
                throw Invalid(option, "must be in [0,1]");
            }
        } else if (option == "--seed") {
            options.seed = ParseUnsigned<uint64_t>(option, value);
        } else if (option == "--wait-mode") {
            if (value != "block" && value != "noblock") {
                throw Invalid(option, "must be block or noblock");
            }
            options.blockWait = value == "block";
        } else {
            throw Invalid(option, "is not a recognized option");
        }
    }
    if (!haveOperation || options.output.empty()) {
        throw std::invalid_argument("--operation and --output are required");
    }
    if (options.config.empty()) {
        options.config = ConfigPathFromEnvironment("RDMA_KV_CONFIG", "rdma_example.cfg");
    }
    if (options.endpoint.empty()) {
        const auto sibling = std::filesystem::path(options.config).parent_path() / "rdma_endpoint.cfg";
        options.endpoint = ConfigPathFromEnvironment("RDMA_KV_ENDPOINT_CONFIG", sibling.string());
    }
    if (IsExists(options.operation) && options.inflight != 1) {
        throw Invalid("--inflight-batches", "must be 1 for EXISTS operations");
    }
    if (options.allDevices && !options.workerGroup.empty()) {
        throw Invalid("--worker-group", "requires a single logical device");
    }
    if (!options.allDevices && options.workers.value_or(1) != 1) {
        throw Invalid("--workers", "requires --device all_devices when greater than 1");
    }
    ValidateSizes(options);
    return options;
}

std::string JsonString(std::string_view value)
{
    constexpr char hex[] = "0123456789abcdef";
    std::string result = "\"";
    for (const char ch : value) {
        const auto byte = static_cast<unsigned char>(ch);
        if (ch == '\\' || ch == '"') {
            result += '\\';
            result += ch;
        } else if (byte < 0x20) {
            result += "\\u00";
            result += hex[byte >> 4];
            result += hex[byte & 0x0F];
        } else {
            result += ch;
        }
    }
    result += '"';
    return result;
}

void WriteSample(std::ostream& out, const Sample& sample, const char* phase)
{
    out << "{\"phase\":" << JsonString(phase)
        << ",\"batch\":" << sample.batch
        << ",\"slot\":" << sample.slot
        << ",\"first_task_id\":" << sample.firstTask
        << ",\"start_ns\":" << sample.startNs
        << ",\"latency_ns\":" << sample.latencyNs
        << ",\"submit_ns\":" << sample.submitNs
        << ",\"wait_ns\":" << sample.waitNs
        << ",\"sdk_calls\":" << sample.sdkCalls
        << ",\"request_entries\":" << sample.requestEntries
        << ",\"keys\":" << sample.keys
        << ",\"expected_exists_hits\":" << sample.expectedHits
        << ",\"expected_prefix_hits\":" << sample.prefixHits
        << ",\"observed_prefix_hits\":"
        << (sample.observedPrefixHits ? std::to_string(*sample.observedPrefixHits) : "null")
        << ",\"timeout\":" << JsonBool(sample.timeout)
        << ",\"exists_mismatch\":" << JsonBool(sample.existsMismatch)
        << ",\"ok\":" << JsonBool(sample.error.empty())
        << ",\"error\":" << JsonString(sample.error) << "}\n";
    if (!out) {
        throw std::runtime_error("could not write benchmark sample");
    }
}

WindowStats Summarize(const Window& window)
{
    WindowStats stats;
    stats.batches = window.samples.size();
    stats.latencies.reserve(stats.batches);
    for (const Sample& sample : window.samples) {
        stats.timeouts += sample.timeout;
        stats.existsMismatches += sample.existsMismatch;
        if (!sample.error.empty()) {
            continue;
        }
        stats.latencies.push_back(sample.latencyNs);
        stats.successfulKeys += sample.keys;
        stats.sdkCalls += sample.sdkCalls;
        stats.requestEntries += sample.requestEntries;
        stats.expectedHits += sample.expectedHits;
    }
    return stats;
}

void MergeStats(WindowStats& totals, WindowStats&& worker)
{
    totals.batches += worker.batches;
    totals.successfulKeys += worker.successfulKeys;
    totals.sdkCalls += worker.sdkCalls;
    totals.requestEntries += worker.requestEntries;
    totals.expectedHits += worker.expectedHits;
    totals.timeouts += worker.timeouts;
    totals.existsMismatches += worker.existsMismatches;
    if (totals.latencies.empty()) {
        totals.latencies = std::move(worker.latencies);
    } else {
        totals.latencies.insert(totals.latencies.end(), worker.latencies.begin(), worker.latencies.end());
    }
}

void WriteWorkerResult(const std::filesystem::path& path, const WorkerResult& result)
{
    const WindowStats& stats = result.stats;
    std::ofstream out(path);
    out << std::setprecision(std::numeric_limits<double>::max_digits10) << result.seconds << ' '
        << result.verified << ' ' << stats.batches << ' ' << stats.successfulKeys << ' '
        << stats.sdkCalls << ' ' << stats.requestEntries << ' ' << stats.expectedHits << ' '
        << stats.timeouts << ' ' << stats.existsMismatches << ' ' << stats.latencies.size() << '\n';
    for (uint64_t latency : stats.latencies) {
        out << latency << '\n';
    }
    out.close();
    if (!out) {
        throw std::runtime_error("could not write worker results " + path.string());
    }
}

WorkerResult ReadWorkerResult(const std::filesystem::path& path)
{
    WorkerResult result;
    WindowStats& stats = result.stats;
    size_t successfulBatches = 0;
    std::ifstream in(path);
    const auto invalid = [&path] { return std::runtime_error("invalid worker results " + path.string()); };
    if (!(in >> result.seconds >> result.verified >> stats.batches >> stats.successfulKeys >>
          stats.sdkCalls >> stats.requestEntries >> stats.expectedHits >> stats.timeouts >>
          stats.existsMismatches >> successfulBatches) || !std::isfinite(result.seconds) ||
        result.seconds < 0 || successfulBatches > stats.batches) {
        throw invalid();
    }
    for (size_t i = 0; i < successfulBatches; ++i) {
        uint64_t latency = 0;
        if (!(in >> latency)) {
            throw invalid();
        }
        stats.latencies.push_back(latency);
    }
    if (!(in >> std::ws).eof()) {
        throw invalid();
    }
    return result;
}

void WriteSummary(const std::filesystem::path& path, const Options& options,
                  size_t batchSize, size_t repeat, size_t objectBytes, const WorkerResult& result,
                  const std::string& error, uint64_t measurementStartNs,
                  const std::vector<uint32_t>& devices)
{
    const WindowStats& stats = result.stats;
    auto latencies = stats.latencies;
    std::sort(latencies.begin(), latencies.end());
    const auto failed = stats.batches - latencies.size();
    const double itemRate = result.seconds > 0 ? static_cast<double>(stats.successfulKeys) / result.seconds : 0;
    const double gibRate = IsExists(options.operation) ? 0 :
                           itemRate * static_cast<double>(objectBytes) / kBytesPerGiB;

    std::ofstream out(path);
    out << std::setprecision(std::numeric_limits<double>::max_digits10)
        << "{\n  \"backend\": \"nids\""
        << ",\n  \"operation\": " << JsonString(OperationName(options.operation))
        << ",\n  \"deployment_label\": " << JsonString(options.deploymentLabel)
        << ",\n  \"repeat\": " << repeat
        << ",\n  \"batch_size\": " << batchSize
        << ",\n  \"inflight_batches\": " << options.inflight
        << ",\n  \"object_bytes\": " << objectBytes
        << ",\n  \"exists_hit_ratio\": " << options.hitRatio
        << ",\n  \"elapsed_seconds\": " << result.seconds
        << ",\n  \"batches\": " << stats.batches
        << ",\n  \"successful_batches\": " << latencies.size()
        << ",\n  \"failed_batches\": " << failed
        << ",\n  \"successful_items\": " << stats.successfulKeys
        << ",\n  \"items_per_second\": " << itemRate
        << ",\n  \"effective_gib_per_second\": " << gibRate
        << ",\n  \"sdk_calls\": " << stats.sdkCalls
        << ",\n  \"request_entries\": " << stats.requestEntries
        << ",\n  \"exists_hit_keys\": " << stats.expectedHits
        << ",\n  \"exists_mismatches\": " << stats.existsMismatches
        << ",\n  \"timeouts\": " << stats.timeouts
        << ",\n  \"verified\": " << JsonBool(result.verified)
        << ",\n  \"error\": " << JsonString(error);
    if (measurementStartNs != 0) {
        out << ",\n  \"measurement_start_monotonic_ns\": \"" << measurementStartNs << '"';
    }
    if (!devices.empty()) {
        out << ",\n  \"devices\": ";
        WriteList(out, devices);
    }
    out << ",\n  \"p50_ms\": ";
    WritePercentile(out, latencies, 50);
    out << ",\n  \"p95_ms\": ";
    WritePercentile(out, latencies, 95);
    out << ",\n  \"p99_ms\": ";
    WritePercentile(out, latencies, 99);
    out << "\n}\n";
    out.close();
    if (!out) {
        throw std::runtime_error("could not write benchmark summary " + path.string());
    }

    std::ostringstream line;
    line << std::fixed << std::setprecision(3)
         << "[result] batch_size=" << batchSize << " repeat=" << repeat
         << " workers=" << (devices.empty() ? 1 : devices.size()) << " elapsed_s=" << result.seconds
         << " successful_batches=" << latencies.size() << " failed_batches=" << failed
         << " successful_items=" << stats.successfulKeys << " timeouts=" << stats.timeouts
         << " exists_mismatches=" << stats.existsMismatches
         << " sdk_calls=" << stats.sdkCalls << " request_entries=" << stats.requestEntries << '\n'
         << "[result] keys/s=" << itemRate << " logical_GiB/s=" << gibRate << " p50_ms=";
    WritePercentile(line, latencies, 50, "n/a");
    line << " p95_ms=";
    WritePercentile(line, latencies, 95, "n/a");
    line << " p99_ms=";
    WritePercentile(line, latencies, 99, "n/a");
    line << " verified=" << JsonBool(result.verified) << " report=" << JsonString(path.string());
    if (!error.empty()) {
        line << " error=" << JsonString(error);
    }
    std::cout << line.str() << '\n' << std::flush;
}

}  // namespace nids_bench
