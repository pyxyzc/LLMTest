#include "benchmark_devices.h"
#include "benchmark_report.h"

#include <acl/acl.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <iostream>
#include <numeric>
#include <random>
#include <stdexcept>
#include <utility>

#include "kv/rdma_aiv_ops.h"
#include "kv/rdma_kv_config.h"

namespace nids_bench {
namespace {

using Clock = std::chrono::steady_clock;
using rdma_kv::BlockKey;
using rdma_kv::ERROR_CODE;
constexpr size_t kFragmentBytes = 128 * 1024;
constexpr size_t kConnectorTaskEntries = 1024;

uint64_t Ns(Clock::duration duration)
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(duration).count();
}

bool IsExists(Operation operation)
{
    return operation == Operation::ExistsNative || operation == Operation::ExistsPerKey;
}

uint64_t Mix(uint64_t value)
{
    value = (value ^ (value >> 30)) * 0xBF58476D1CE4E5B9ULL;
    value = (value ^ (value >> 27)) * 0x94D049BB133111EBULL;
    return value ^ (value >> 31);
}

void CheckAcl(aclError result, const char* call)
{
    if (result != ACL_SUCCESS) {
        throw std::runtime_error(std::string(call) + " failed: " + std::to_string(result));
    }
}

std::string SdkError(const char* call, ERROR_CODE result, uint64_t task = 0)
{
    return std::string(call) + " failed: " + rdma_kv::aiv_error_string(result) +
           " (" + std::to_string(result) + ")" + (task ? " task=" + std::to_string(task) : "");
}

std::ofstream OpenOutput(const std::filesystem::path& path)
{
    std::ofstream file;
    file.exceptions(std::ios::failbit | std::ios::badbit);
    file.open(path);
    return file;
}

class DeviceSession {
public:
    ~DeviceSession()
    {
        if (registered_) rdma_kv::aiv_destroy();
        if (stream_) aclrtDestroyStream(stream_);
        for (auto* buffer : allocated_) aclrtFree(buffer);
        if (device_ >= 0) aclrtResetDevice(device_);
        if (initialized_) aclFinalize();
    }

    void Init(uint32_t device, const std::vector<size_t>& sizes, size_t layers, size_t slots)
    {
        CheckAcl(aclInit(nullptr), "aclInit");
        initialized_ = true;
        CheckAcl(aclrtSetDevice(static_cast<int32_t>(device)), "aclrtSetDevice");
        device_ = static_cast<int32_t>(device);
        CheckAcl(aclrtCreateStream(&stream_), "aclrtCreateStream");

        const size_t count = layers * sizes.size();
        allocated_.reserve(count);
        std::vector<uint64_t> addresses;
        std::vector<uint64_t> lengths;
        addresses.reserve(count);
        lengths.reserve(count);
        for (size_t layer = 0; layer < layers; ++layer) {
            for (size_t size : sizes) {
                void* ptr = nullptr;
                CheckAcl(aclrtMalloc(&ptr, size * slots, ACL_MEM_MALLOC_HUGE_FIRST), "aclrtMalloc");
                allocated_.push_back(ptr);
                addresses.push_back(reinterpret_cast<uintptr_t>(ptr));
                lengths.push_back(size * slots);
            }
        }
        const auto result = rdma_kv::aiv_init(addresses, lengths);
        if (result != rdma_kv::AIV_SUCCESS) throw std::runtime_error(SdkError("aiv_init", result));
        registered_ = true;
        addresses_ = rdma_kv::aiv_get_cache_addrs();
        if (addresses_.size() != count || std::count(addresses_.begin(), addresses_.end(), 0) != 0) {
            throw std::runtime_error("aiv_get_cache_addrs returned invalid registered addresses");
        }
    }

    uintptr_t Stream() const { return reinterpret_cast<uintptr_t>(stream_); }
    void* Address(size_t mr, size_t offset) const
    {
        return reinterpret_cast<void*>(static_cast<uintptr_t>(addresses_[mr] + offset));
    }

private:
    bool initialized_ = false;
    bool registered_ = false;
    int32_t device_ = -1;
    aclrtStream stream_ = nullptr;
    std::vector<void*> allocated_;
    std::vector<uint64_t> addresses_;
};

struct Fragment {
    size_t region;
    size_t offset;
    size_t storageOffset;
    size_t bytes;
};

struct Job {
    Sample sample;
    Clock::time_point started;
    std::vector<BlockKey> keys;
    std::vector<size_t> order;
    std::vector<bool> hits;
    size_t entriesDone = 0;
    size_t taskEntries = 0;
    uint64_t task = 0;
};

class Benchmark {
public:
    Benchmark(const Options& options, DeviceSession& device, uint32_t kvnsid, size_t entryLimit,
              uint64_t runId, size_t maxBatch)
        : options_(options), device_(device), kvnsid_(kvnsid), entryLimit_(entryLimit),
          runId_(runId), maxBatch_(maxBatch), keysFile_(OpenOutput(options.output / "keys.jsonl"))
    {
        for (size_t region = 0; region < options_.regionBytes.size(); ++region) {
            const size_t size = options_.regionBytes[region];
            for (size_t offset = 0; offset < size; offset += kFragmentBytes) {
                fragments_.push_back({region, offset, layerBytes_ + offset,
                                      std::min(kFragmentBytes, size - offset)});
            }
            layerBytes_ += size;
        }
    }

    void RunRepeat(size_t batch, size_t repeat)
    {
        const auto directory = options_.output / ("batch-" + std::to_string(batch));
        std::filesystem::create_directory(directory);
        auto samples = OpenOutput(directory / ("samples-" + std::to_string(repeat) + ".jsonl"));
        std::vector<std::vector<BlockKey>> fixtures, warmupKeys, measuredKeys;
        const bool put = options_.operation == Operation::Put;
        const bool get = options_.operation == Operation::Get;
        Window warmup, measured;
        std::optional<Clock::time_point> measurementStart;
        std::string error;
        std::string_view phase;
        const auto progress = [&](std::string_view next) {
            phase = next;
            std::cout << "[round] device=" << options_.device << " batch_size=" << batch
                      << " repeat=" << repeat << '/' << options_.repeats
                      << " phase=" << phase << std::endl;
        };
        try {
            progress("prepare");
            if (put) {
                for (size_t slot = 0; slot < options_.inflight; ++slot) Fill(slot, batch, false);
                if (options_.warmupSeconds > 0) {
                    warmupKeys = MakeWrites(batch, repeat, "warmup", options_.warmupPutBatches);
                }
                measuredKeys = MakeWrites(batch, repeat, "measurement", options_.maxPutBatches);
            } else {
                fixtures = MakeWrites(batch, repeat, "prefill", options_.inflight);
                for (size_t slot = 0; slot < fixtures.size(); ++slot) {
                    Fill(slot, batch, false);
                    CheckTransfer(Operation::Put, fixtures[slot], slot, "prefill");
                    if (get) {
                        Fill(slot, batch, true);
                        CheckTransfer(Operation::Get, fixtures[slot], slot, "preflight GET");
                        Verify(slot, NaturalOrder(batch));
                    } else {
                        Job job;
                        job.keys = fixtures[slot];
                        job.hits.assign(batch, true);
                        Query(job);
                        if (!job.sample.error.empty()) throw std::runtime_error(job.sample.error);
                    }
                }
            }

            std::vector<std::vector<size_t>> lastRead(options_.inflight);
            if (options_.warmupSeconds > 0 && (!put || !warmupKeys.empty())) progress("warmup");
            warmup = Measure(batch, options_.warmupSeconds, warmupKeys, fixtures,
                             repeat, true, lastRead);
            CheckWindow(warmup, "warmup");
            if (get) {
                // Preflight and warmup may have left the expected bytes in these buffers.
                for (size_t slot = 0; slot < options_.inflight; ++slot) Fill(slot, batch, true);
            }
            lastRead.assign(options_.inflight, {});
            progress(options_.workerGroup.empty() ? "measure" : "wait_for_measurement");
            measurementStart = BeginMeasurement(options_, batch, repeat);
            phase = "measure";
            measured = Measure(batch, options_.durationSeconds, measuredKeys, fixtures,
                               repeat, false, lastRead, measurementStart);
            EndMeasurement(options_, batch, repeat);
            CheckWindow(measured, "measurement");
            if (measured.samples.empty()) throw std::runtime_error("measurement completed zero batches");

            progress("verify");
            if (put) {
                const auto order = NaturalOrder(batch);
                for (const auto& sample : measured.samples) {
                    Fill(sample.slot, batch, true);
                    CheckTransfer(Operation::Get, measuredKeys[sample.batch], sample.slot, "PUT readback");
                    Verify(sample.slot, order);
                }
            } else if (get) {
                for (size_t slot = 0; slot < lastRead.size(); ++slot) {
                    if (!lastRead[slot].empty()) Verify(slot, lastRead[slot]);
                }
            }
            if (options_.cleanup) {
                progress("cleanup");
                if (put) {
                    for (const auto& sample : warmup.samples) Delete(warmupKeys[sample.batch]);
                    for (const auto& sample : measured.samples) Delete(measuredKeys[sample.batch]);
                } else {
                    for (const auto& keys : fixtures) Delete(keys);
                }
            }
        } catch (const std::exception& failure) {
            error = std::string(phase) + ": " + failure.what();
        }

        for (const auto& sample : warmup.samples) WriteSample(samples, sample, "warmup");
        for (const auto& sample : measured.samples) WriteSample(samples, sample, "measurement");
        samples.close();
        const WorkerResult result{measured.seconds, error.empty(), Summarize(measured)};
        const uint64_t measurementStartNs = measurementStart ? Ns(measurementStart->time_since_epoch()) : 0;
        WriteSummary(directory / ("summary-" + std::to_string(repeat) + ".json"), options_,
                     batch, repeat, ObjectBytes(), result, error, measurementStartNs);
        PublishWorkerResult(options_, batch, repeat, result);
        if (!error.empty()) throw std::runtime_error(error);
    }

    size_t ObjectBytes() const { return layerBytes_ * options_.layers; }

private:
    BlockKey NewKey()
    {
        const uint64_t low = Mix(runId_ + ++nextKey_);
        return {low, options_.keyBytes == 10 ? Mix(low ^ runId_) & 0xffffULL : 0ULL};
    }

    std::vector<std::vector<BlockKey>> MakeWrites(size_t batch, size_t repeat,
                                                  const char* phase, size_t count)
    {
        std::vector<std::vector<BlockKey>> writes(count);
        for (size_t group = 0; group < count; ++group) {
            auto& keys = writes[group];
            keys.reserve(batch);
            keysFile_ << "{\"batch_size\":" << batch << ",\"repeat\":" << repeat
                      << ",\"phase\":" << JsonString(phase) << ",\"batch\":" << group
                      << ",\"slot\":" << group % options_.inflight << ",\"keys\":[";
            for (size_t i = 0; i < batch; ++i) {
                const auto key = NewKey();
                keys.push_back(key);
                // Strings preserve the full uint64_t in JSON consumers.
                keysFile_ << (i == 0 ? "" : ",") << "{\"low\":\"" << key.key_low
                          << "\",\"high\":\"" << key.key_high << "\"}";
            }
            keysFile_ << "]}\n";
        }
        keysFile_.flush();
        return writes;
    }

    static std::vector<size_t> NaturalOrder(size_t count)
    {
        std::vector<size_t> order(count);
        std::iota(order.begin(), order.end(), size_t{0});
        return order;
    }

    void Payload(uint8_t* dest, size_t bytes, size_t mr, size_t slot, size_t index) const
    {
        const uint64_t salt = Mix(Mix(options_.seed ^ mr) + maxBatch_ * slot + index);
        for (size_t offset = 0; offset < bytes; offset += sizeof(uint64_t)) {
            const uint64_t word = Mix(salt + offset);
            std::memcpy(dest + offset, &word, sizeof(word));
        }
    }

    void Fill(size_t slot, size_t batch, bool poison)
    {
        for (size_t mr = 0; mr < options_.layers * options_.regionBytes.size(); ++mr) {
            const size_t bytes = options_.regionBytes[mr % options_.regionBytes.size()];
            const size_t total = batch * bytes;
            void* address = device_.Address(mr, slot * maxBatch_ * bytes);
            if (poison) {
                CheckAcl(aclrtMemset(address, total, 0xA5, total), "aclrtMemset");
                continue;
            }
            std::vector<uint8_t> host(total);
            for (size_t index = 0; index < batch; ++index) {
                Payload(host.data() + index * bytes, bytes, mr, slot, index);
            }
            CheckAcl(aclrtMemcpy(address, total, host.data(), total, ACL_MEMCPY_HOST_TO_DEVICE),
                     "aclrtMemcpy H2D");
        }
    }

    void Verify(size_t slot, const std::vector<size_t>& order)
    {
        for (size_t mr = 0; mr < options_.layers * options_.regionBytes.size(); ++mr) {
            const size_t bytes = options_.regionBytes[mr % options_.regionBytes.size()];
            const size_t total = order.size() * bytes;
            std::vector<uint8_t> actual(total), expected(bytes);
            CheckAcl(aclrtMemcpy(actual.data(), total, device_.Address(mr, slot * maxBatch_ * bytes),
                                 total, ACL_MEMCPY_DEVICE_TO_HOST), "aclrtMemcpy D2H");
            for (size_t index = 0; index < order.size(); ++index) {
                Payload(expected.data(), bytes, mr, slot, order[index]);
                if (std::memcmp(expected.data(), actual.data() + index * bytes, bytes) != 0) {
                    throw std::runtime_error("payload mismatch: mr=" + std::to_string(mr) +
                                             " slot=" + std::to_string(slot) +
                                             " block=" + std::to_string(index));
                }
            }
        }
    }

    void RecordError(Job& job, const char* call, ERROR_CODE result)
    {
        job.sample.error = SdkError(call, result, job.task);
        job.sample.timeout = result == rdma_kv::AIV_ERR_WAIT_TIMEOUT ||
                             result == rdma_kv::AIV_ERR_FLOW_CONTROL_TIMEOUT ||
                             result == rdma_kv::AIV_ERR_SERVER_IO_TIMEOUT;
    }

    bool TransferDone(const Job& job) const
    {
        return job.entriesDone == job.keys.size() * fragments_.size() * options_.layers;
    }

    void Submit(Operation operation, Job& job)
    {
        const size_t entriesPerLayer = job.keys.size() * fragments_.size();
        const size_t layer = job.entriesDone / entriesPerLayer;
        const size_t first = job.entriesDone % entriesPerLayer;
        const size_t count = std::min(entryLimit_, entriesPerLayer - first);
        std::vector<uint64_t> mrIds(count), mrOffsets(count), storageOffsets(count), lengths(count);
        std::vector<BlockKey> keys(count);
        for (size_t index = 0; index < count; ++index) {
            const size_t idx = first + index;
            const size_t block = idx % job.keys.size();
            const auto& fragment = fragments_[idx / job.keys.size()];
            mrIds[index] = layer * options_.regionBytes.size() + fragment.region;
            mrOffsets[index] = (job.sample.slot * maxBatch_ + block) *
                               options_.regionBytes[fragment.region] + fragment.offset;
            storageOffsets[index] = layer * layerBytes_ + fragment.storageOffset;
            lengths[index] = fragment.bytes;
            keys[index] = job.keys[block];
        }

        const auto task = ++nextTask_;
        if (job.sample.firstTask == 0) job.sample.firstTask = task;
        job.task = task;
        job.taskEntries = count;
        const auto put = operation == Operation::Put;
        const auto start = Clock::now();
        const auto result = put
            ? rdma_kv::aiv_put_batch(device_.Stream(), task, mrIds, kvnsid_, keys, mrOffsets,
                                     storageOffsets, lengths)
            : rdma_kv::aiv_get_batch(device_.Stream(), task, mrIds, kvnsid_, keys, mrOffsets,
                                     storageOffsets, lengths);
        job.sample.submitNs += Ns(Clock::now() - start);
        ++job.sample.sdkCalls;
        job.sample.requestEntries += count;
        if (result != rdma_kv::AIV_SUCCESS) RecordError(job, put ? "aiv_put_batch" : "aiv_get_batch", result);
    }

    void Wait(Job& job)
    {
        std::vector<uint8_t> statuses;
        const auto mode = options_.blockWait ? rdma_kv::AivWaitMode::Block : rdma_kv::AivWaitMode::NoBlock;
        const auto start = Clock::now();
        const auto result = rdma_kv::aiv_wait(device_.Stream(), job.task, statuses, mode);
        job.sample.waitNs += Ns(Clock::now() - start);
        ++job.sample.sdkCalls;
        if (result != rdma_kv::AIV_SUCCESS) RecordError(job, "aiv_wait", result);
        const auto bad = std::find_if(statuses.begin(), statuses.end(), [](uint8_t value) { return value != 0; });
        if (bad != statuses.end()) {
            if (job.sample.error.empty()) {
                job.sample.error = "aiv_wait returned failed entry task=" + std::to_string(job.task);
            }
            job.sample.error += " entry=" + std::to_string(bad - statuses.begin()) +
                                " status=" + std::to_string(*bad);
        } else if (job.sample.error.empty() && statuses.size() != job.taskEntries) {
            job.sample.error = "aiv_wait status count mismatch task=" + std::to_string(job.task);
        }
        job.entriesDone += job.taskEntries;
    }

    void Query(Job& job)
    {
        uint64_t prefix = 0;
        std::vector<bool> hits;
        const bool native = options_.operation == Operation::ExistsNative;
        const auto start = Clock::now();
        const auto result = native ? rdma_kv::aiv_exist_prefix(kvnsid_, job.keys, prefix)
                                   : rdma_kv::aiv_exist(kvnsid_, job.keys, hits);
        job.sample.submitNs = Ns(Clock::now() - start);
        job.sample.sdkCalls = 1;
        job.sample.requestEntries = job.keys.size();
        job.sample.expectedHits = std::count(job.hits.begin(), job.hits.end(), true);
        job.sample.prefixHits = std::find(job.hits.begin(), job.hits.end(), false) - job.hits.begin();
        if (native && result == rdma_kv::AIV_SUCCESS) job.sample.observedPrefixHits = prefix;
        if (result != rdma_kv::AIV_SUCCESS) {
            RecordError(job, native ? "aiv_exist_prefix" : "aiv_exist", result);
        } else if (native ? prefix != job.sample.prefixHits : hits != job.hits) {
            job.sample.existsMismatch = true;
            if (native) {
                job.sample.error = "EXISTS prefix mismatch: expected=" +
                                   std::to_string(job.sample.prefixHits) + " actual=" +
                                   std::to_string(prefix);
            } else if (hits.size() != job.hits.size()) {
                job.sample.error = "EXISTS per-key result count mismatch: actual=" +
                                   std::to_string(hits.size());
            } else {
                const auto mismatch = std::mismatch(hits.begin(), hits.end(), job.hits.begin());
                job.sample.error = "EXISTS per-key result mismatch at index=" +
                                   std::to_string(mismatch.first - hits.begin());
            }
        }
    }

    void CheckTransfer(Operation operation, const std::vector<BlockKey>& keys, size_t slot,
                       const char* phase)
    {
        Job job;
        job.keys = keys;
        job.sample.slot = slot;
        while (!TransferDone(job)) {
            Submit(operation, job);
            if (job.sample.error.empty()) Wait(job);
            if (!job.sample.error.empty()) {
                throw std::runtime_error(std::string(phase) + ": " + job.sample.error);
            }
        }
    }

    void Delete(const std::vector<BlockKey>& keys)
    {
        std::vector<bool> deleted;
        uint64_t count = 0;
        const auto result = rdma_kv::aiv_delete(kvnsid_, keys, deleted, count);
        if (result != rdma_kv::AIV_SUCCESS) throw std::runtime_error(SdkError("aiv_delete", result));
        if (count != keys.size() || deleted.size() != count ||
            std::find(deleted.begin(), deleted.end(), false) != deleted.end()) {
            throw std::runtime_error("aiv_delete returned incomplete cleanup");
        }
    }

    Job MakeJob(size_t batch, size_t slot, size_t sequence, std::mt19937_64& random,
                const std::vector<std::vector<BlockKey>>& writes,
                const std::vector<std::vector<BlockKey>>& fixtures)
    {
        Job job;
        job.sample.keys = batch;
        job.sample.slot = slot;
        job.sample.batch = sequence;
        if (options_.operation == Operation::Put) {
            job.keys = writes[sequence];
            return job;
        }
        job.order = NaturalOrder(batch);
        std::shuffle(job.order.begin(), job.order.end(), random);
        job.keys.reserve(batch);
        if (options_.operation == Operation::Get) {
            for (size_t index : job.order) job.keys.push_back(fixtures[slot][index]);
            return job;
        }
        const long double hitsPerBatch = static_cast<long double>(batch) * options_.hitRatio;
        const size_t hits = static_cast<size_t>(std::round((sequence + 1) * hitsPerBatch) -
                                               std::round(sequence * hitsPerBatch));
        auto hitOrder = NaturalOrder(batch);
        std::shuffle(hitOrder.begin(), hitOrder.end(), random);
        job.hits.reserve(batch);
        for (size_t index : job.order) {
            job.hits.push_back(index < hits);
            job.keys.push_back(index < hits ? fixtures[0][hitOrder[index]] : NewKey());
        }
        return job;
    }

    Window Measure(size_t batch, double seconds, const std::vector<std::vector<BlockKey>>& writes,
                   const std::vector<std::vector<BlockKey>>& fixtures, size_t repeat, bool warmup,
                   std::vector<std::vector<size_t>>& lastRead,
                   std::optional<Clock::time_point> scheduledStart = std::nullopt)
    {
        Window window;
        if (seconds == 0 || (options_.operation == Operation::Put && writes.empty())) return window;
        std::mt19937_64 random(options_.seed + repeat + (warmup ? 100000 : 0));
        std::deque<Job> pending;
        std::deque<size_t> slots;
        for (size_t slot = 0; slot < options_.inflight; ++slot) slots.push_back(slot);
        size_t sequence = 0;
        bool failed = false;
        const auto epoch = scheduledStart.value_or(Clock::now());
        const auto canSubmit = [&] {
            return !failed && (options_.operation != Operation::Put || sequence < writes.size()) &&
                   std::chrono::duration<double>(Clock::now() - epoch).count() < seconds;
        };
        const auto finish = [&](Job& job) {
            job.sample.latencyNs = IsExists(options_.operation) ? job.sample.submitNs
                                                                : Ns(Clock::now() - job.started);
            failed |= !job.sample.error.empty();
            if (!job.order.empty() && options_.operation == Operation::Get && job.sample.error.empty()) {
                lastRead[job.sample.slot] = std::move(job.order);
            }
            slots.push_back(job.sample.slot);
            window.samples.push_back(std::move(job.sample));
        };

        while (canSubmit() || !pending.empty()) {
            while (!slots.empty() && canSubmit()) {
                const size_t slot = slots.front();
                slots.pop_front();
                Job job = MakeJob(batch, slot, sequence++, random, writes, fixtures);
                job.started = Clock::now();
                job.sample.startNs = Ns(job.started - epoch);
                if (IsExists(options_.operation)) {
                    Query(job);
                    finish(job);
                    continue;
                }
                Submit(options_.operation, job);
                if (!job.sample.error.empty()) finish(job);
                else pending.push_back(std::move(job));
            }
            if (pending.empty()) break;
            Job job = std::move(pending.front());
            pending.pop_front();
            Wait(job);
            if (job.sample.error.empty() && !TransferDone(job)) {
                if (failed) job.sample.error = "remaining chunks skipped after another batch failed";
                else Submit(options_.operation, job);
                if (job.sample.error.empty()) {
                    pending.push_back(std::move(job));
                    continue;
                }
            }
            finish(job);
        }
        window.seconds = std::chrono::duration<double>(Clock::now() - epoch).count();
        return window;
    }

    static void CheckWindow(const Window& window, const char* phase)
    {
        for (const auto& sample : window.samples) {
            if (!sample.error.empty()) {
                throw std::runtime_error(std::string(phase) + " batch=" + std::to_string(sample.batch) +
                                         ": " + sample.error);
            }
        }
    }

    const Options& options_;
    DeviceSession& device_;
    uint32_t kvnsid_;
    size_t entryLimit_;
    uint64_t runId_;
    size_t maxBatch_;
    std::ofstream keysFile_;
    std::vector<Fragment> fragments_;
    size_t layerBytes_ = 0;
    uint64_t nextKey_ = 0;
    uint64_t nextTask_ = 0;
};

void WriteArray(std::ostream& file, const std::vector<size_t>& values)
{
    file << '[';
    for (size_t i = 0; i < values.size(); ++i) file << (i == 0 ? "" : ",") << values[i];
    file << ']';
}

void WriteConfig(const Options& options, const rdma_kv::KvConfig& config, uint64_t runId,
                 uint32_t kvnsid, size_t objectBytes, size_t entryLimit)
{
    auto file = OpenOutput(options.output / "config.json");
    file << "{\n  \"sdk\":\"NIDS\",\n  \"backend\":\"nids\",\n  \"operation\":"
         << JsonString(OperationName(options.operation))
         << ",\n  \"deployment_label\":" << JsonString(options.deploymentLabel)
         << ",\n  \"client_config\":" << JsonString(options.config)
         << ",\n  \"endpoint_config\":" << JsonString(options.endpoint)
         << ",\n  \"oob_transport\":" << JsonString(config.oobTransport == XRT_OOB_TRANSPORT_RASOCKET
                                                        ? "rasocket" : "tcp")
         << ",\n  \"pid\":" << getpid() << ",\n  \"run_id\":\"" << runId << '"'
         << ",\n  \"device\":" << options.device << ",\n  \"kvnsid\":" << kvnsid
         << ",\n  \"key_bytes\":" << options.keyBytes << ",\n  \"object_bytes\":" << objectBytes
         << ",\n  \"layers\":" << options.layers << ",\n  \"region_bytes\":";
    WriteArray(file, options.regionBytes);
    file << ",\n  \"batch_sizes\":";
    WriteArray(file, options.batchSizes);
    file << ",\n  \"inflight_batches\":" << options.inflight << ",\n  \"repeats\":" << options.repeats
         << ",\n  \"warmup_seconds\":" << options.warmupSeconds
         << ",\n  \"duration_seconds\":" << options.durationSeconds
         << ",\n  \"warmup_put_batches\":" << options.warmupPutBatches
         << ",\n  \"max_put_batches\":" << options.maxPutBatches
         << ",\n  \"exists_hit_ratio\":" << options.hitRatio << ",\n  \"seed\":\"" << options.seed << '"'
         << ",\n  \"cleanup\":" << std::boolalpha << options.cleanup
         << ",\n  \"wait_mode\":" << JsonString(options.blockWait ? "block" : "noblock")
         << ",\n  \"client_debug\":" << config.debug
         << ",\n  \"send_cq_wait\":" << config.sendCqWait
         << ",\n  \"qp_count\":" << rdma_kv::aiv_qp_count()
         << ",\n  \"effective_entries_per_ip\":" << rdma_kv::aiv_effective_max_inflight_kv_per_ip()
         << ",\n  \"effective_entries_per_qp\":" << rdma_kv::aiv_effective_max_inflight_kv_per_qp()
         << ",\n  \"entries_per_task_limit\":" << entryLimit << ",\n  \"endpoints\":[";
    for (size_t i = 0; i < config.ipConfigs.size(); ++i) {
        const auto& endpoint = config.ipConfigs[i];
        file << (i == 0 ? "" : ",") << "\n    {\"local_ip\":" << JsonString(endpoint.localIp)
             << ",\"server_ip\":" << JsonString(endpoint.serverIp) << ",\"port\":" << endpoint.port << '}';
    }
    file << "\n  ]\n}\n";
    file.close();
}

void Run(const Options& options)
{
    rdma_kv::KvConfig config;
    std::string error;
    if (!rdma_kv::LoadKvConfigWithEndpoint(options.config, options.endpoint, options.device, &config, &error)) {
        throw std::runtime_error("Client configuration: " + error);
    }
    if (options.inflight > config.stripeCount) {
        throw std::runtime_error("--inflight-batches exceeds Client stripe_count");
    }
    const size_t maxBatch = *std::max_element(options.batchSizes.begin(), options.batchSizes.end());
    const size_t objectBytes = options.layers * std::accumulate(options.regionBytes.begin(),
                                                               options.regionBytes.end(), size_t{0});
    if (!std::filesystem::create_directories(options.output)) {
        throw std::runtime_error("output directory already exists: " + options.output.string());
    }
    if (setenv("RDMA_KV_CONFIG", options.config.c_str(), 1) != 0 ||
        setenv("RDMA_KV_ENDPOINT_CONFIG", options.endpoint.c_str(), 1) != 0) {
        throw std::runtime_error("could not set SDK configuration environment");
    }
    std::random_device entropy;
    const uint64_t runId = Mix((static_cast<uint64_t>(entropy()) << 32) ^ entropy() ^
                               Ns(Clock::now().time_since_epoch()) ^ static_cast<uint64_t>(getpid()));
    const auto kvnsid = options.kvnsid.value_or(config.kvnsid);
    WriteConfig(options, config, runId, kvnsid, objectBytes, 0);
    PrintRunOptions(options, {options.device});
    std::cout << "[device] device=" << options.device << " pid=" << getpid() << " kvnsid=" << kvnsid
              << " phase=connect oob=" << (config.oobTransport == XRT_OOB_TRANSPORT_RASOCKET ? "rasocket" : "tcp")
              << " peers=" << config.ipConfigs.size() << '\n';
    for (const auto& endpoint : config.ipConfigs) {
        std::cout << "[endpoint] local_ip=" << endpoint.localIp << " server_ip=" << endpoint.serverIp
                  << " port=" << endpoint.port << '\n';
    }
    std::cout << std::flush;

    DeviceSession device;
    device.Init(options.device, options.regionBytes, options.layers, maxBatch * options.inflight);

    // Bound all outstanding entries even when they route to the same peer and QP.
    const size_t peerLimit = rdma_kv::aiv_effective_max_inflight_kv_per_ip();
    const size_t qpLimit = rdma_kv::aiv_effective_max_inflight_kv_per_qp();
    const size_t cellLimit = qpLimit ? std::min(peerLimit, qpLimit) : peerLimit;
    const size_t entryLimit = std::min({kConnectorTaskEntries, static_cast<size_t>(config.maxFlagsPerStripe),
                                        cellLimit / options.inflight});
    if (entryLimit == 0) throw std::runtime_error("no task entries fit negotiated flow-control limits");
    WriteConfig(options, config, runId, kvnsid, objectBytes, entryLimit);
    std::cout << "[device] device=" << options.device << " phase=ready qp_count=" << rdma_kv::aiv_qp_count()
              << " effective_entries_per_ip=" << peerLimit << " effective_entries_per_qp=" << qpLimit
              << " entries_per_task_limit=" << entryLimit << std::endl;
    Benchmark benchmark(options, device, kvnsid, entryLimit, runId, maxBatch);
    for (size_t batch : options.batchSizes) {
        for (size_t repeat = 1; repeat <= options.repeats; ++repeat) benchmark.RunRepeat(batch, repeat);
    }
}

}  // namespace
}  // namespace nids_bench

int main(int argc, char** argv)
{
    if (argc == 2 && (std::string_view(argv[1]) == "--help" || std::string_view(argv[1]) == "-h")) {
        nids_bench::PrintUsage(std::cout);
        return 0;
    }
    try {
        const auto options = nids_bench::ParseOptions(argc, argv);
        if (options.allDevices) return nids_bench::RunAllDevices(argc, argv, options);
        nids_bench::Run(options);
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "nids_kv_benchmark: " << error.what() << '\n';
        return 1;
    }
}
