#include "benchmark_devices.h"

#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <fstream>
#include <iostream>
#include <limits>
#include <numeric>
#include <set>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <utility>

#include "kv/rdma_kv_config.h"

extern char** environ;

namespace nids_bench {
namespace {

using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
using std::filesystem::path;

struct Child {
    uint32_t device;
    pid_t pid;
    std::optional<int> status;
};

std::string DeviceName(uint32_t device)
{
    return "device-" + std::to_string(device);
}

path RoundPath(const path& group, size_t batch, size_t repeat)
{
    return group / ("batch-" + std::to_string(batch) + "-repeat-" + std::to_string(repeat));
}

path WorkerPath(const path& round, uint32_t device, std::string_view phase)
{
    return round / (DeviceName(device) + "." + std::string(phase));
}

path TemporaryPath(path target)
{
    target += ".tmp";
    return target;
}

void Publish(const path& target, std::string_view value = {})
{
    std::filesystem::create_directories(target.parent_path());
    const auto temporary = TemporaryPath(target);
    std::ofstream out;
    out.exceptions(std::ios::badbit | std::ios::failbit);
    out.open(temporary);
    out << value;
    out.close();
    std::filesystem::rename(temporary, target);
}

void CheckCancelled(const path& group)
{
    if (std::filesystem::exists(group / "cancelled")) {
        throw std::runtime_error("multi-device run cancelled, see launcher output and device logs");
    }
}

void WaitForRelease(const path& group, const path& marker)
{
    const auto deadline = Clock::now() + 160s;
    while (!std::filesystem::exists(marker)) {
        CheckCancelled(group);
        if (Clock::now() >= deadline) {
            throw std::runtime_error("timed out waiting for multi-device barrier: " + marker.string());
        }
        std::this_thread::sleep_for(20ms);
    }
    CheckCancelled(group);
}

std::vector<uint32_t> ConfiguredDevices(const Options& options)
{
    std::ifstream endpoint(options.endpoint);
    if (!endpoint) throw std::runtime_error("could not open endpoint config: " + options.endpoint);
    std::set<uint32_t> devices;
    for (std::string line; std::getline(endpoint, line);) {
        line = rdma_kv::Trim(line);
        if (line.empty() || line[0] == '#') continue;
        const auto equal = line.find('=');
        if (equal == std::string::npos) continue;
        std::string base;
        uint32_t device = 0;
        if (rdma_kv::ParseDeviceScopedKey(rdma_kv::Trim(line.substr(0, equal)), &base, &device) &&
            base == "dpu_config") {
            devices.insert(device);
        }
    }
    if (endpoint.bad()) throw std::runtime_error("could not read endpoint config: " + options.endpoint);
    if (devices.empty()) throw std::runtime_error("--device all_devices requires dpu_config[device_id] entries");
    const size_t count = options.workers.value_or(devices.size());
    if (count > devices.size()) {
        throw std::runtime_error("--workers requests " + std::to_string(count) + " devices, endpoint has " +
                                 std::to_string(devices.size()) + " configured device IDs");
    }
    std::vector<uint32_t> selected(devices.begin(), devices.end());
    selected.resize(count);
    for (uint32_t device : selected) {
        if (device > static_cast<uint32_t>(std::numeric_limits<int32_t>::max())) {
            throw std::runtime_error("endpoint device ID exceeds the ACL logical device range");
        }
        rdma_kv::KvConfig config;
        std::string error;
        if (!rdma_kv::LoadKvConfigWithEndpoint(options.config, options.endpoint, device, &config, &error)) {
            throw std::runtime_error(DeviceName(device) + " Client configuration: " + error);
        }
        if (options.inflight > config.stripeCount) {
            throw std::runtime_error("--inflight-batches exceeds Client stripe_count");
        }
    }
    return selected;
}

Child Launch(int argc, char** argv, const path& group, const path& output, uint32_t device)
{
    std::string id = std::to_string(device);
    std::string childOutput = (output / DeviceName(device)).string();
    std::string log = (output / (DeviceName(device) + ".log")).string();
    std::string groupPath = group.string();
    char groupOption[] = "--worker-group";
    char singleWorker[] = "1";
    std::vector<char*> args(argv, argv + argc);
    for (int i = 1; i + 1 < argc; ++i) {
        const std::string_view arg = args[i];
        if (arg == "--device") args[++i] = id.data();
        else if (arg == "--workers") args[++i] = singleWorker;
        else if (arg == "--output") args[++i] = childOutput.data();
    }
    args.insert(args.end(), {groupOption, groupPath.data(), nullptr});

    posix_spawn_file_actions_t actions;
    int error = posix_spawn_file_actions_init(&actions);
    if (error != 0) throw std::system_error(error, std::generic_category(), "initializing worker file actions");
    pid_t pid = 0;
    error = posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, log.c_str(),
                                            O_WRONLY | O_CREAT | O_EXCL, 0666);
    if (error == 0) error = posix_spawn_file_actions_adddup2(&actions, STDOUT_FILENO, STDERR_FILENO);
    if (error == 0) error = posix_spawnp(&pid, argv[0], &actions, nullptr, args.data(), environ);
    posix_spawn_file_actions_destroy(&actions);
    if (error != 0) throw std::system_error(error, std::generic_category(), "starting " + DeviceName(device));
    std::cout << "started " << DeviceName(device) << " pid=" << pid << " log=" << log << std::endl;
    return {device, pid, std::nullopt};
}

void CheckExit(Child& child, int flags)
{
    if (child.status) return;
    int status = 0;
    pid_t result;
    do {
        result = waitpid(child.pid, &status, flags);
    } while (result < 0 && errno == EINTR);
    if (result < 0) throw std::system_error(errno, std::generic_category(), "waiting for " + DeviceName(child.device));
    if (result > 0) child.status = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}

void WaitForWorkers(std::vector<Child>& children, const path& round, std::string_view phase)
{
    for (;;) {
        bool allPresent = true;
        for (auto& child : children) {
            const auto marker = WorkerPath(round, child.device, phase);
            if (std::filesystem::exists(marker)) continue;
            CheckExit(child, WNOHANG);
            if (child.status && !std::filesystem::exists(marker)) {
                throw std::runtime_error(DeviceName(child.device) + " exited (" +
                                         std::to_string(*child.status) + ") before " + std::string(phase));
            }
            allPresent = false;
        }
        if (allPresent) return;
        std::this_thread::sleep_for(20ms);
    }
}

void AggregateRound(const Options& options, const path& group, const std::vector<uint32_t>& devices,
                    std::vector<Child>& children, size_t batch, size_t repeat)
{
    const auto round = RoundPath(group, batch, repeat);
    const auto destination = options.output / ("batch-" + std::to_string(batch));
    std::filesystem::create_directories(destination);
    WorkerResult aggregate;
    std::string error;
    uint64_t startNs = 0;
    const auto progress = [&](std::string_view phase) {
        std::cout << "[round] workers=" << devices.size() << " batch_size=" << batch
                  << " repeat=" << repeat << '/' << options.repeats << " phase=" << phase << std::endl;
    };
    try {
        progress("wait_for_workers");
        WaitForWorkers(children, round, "ready");
        progress("measure");
        const auto start = Clock::now() + 500ms;
        startNs = std::chrono::duration_cast<std::chrono::nanoseconds>(start.time_since_epoch()).count();
        Publish(round / "start", std::to_string(startNs));
        WaitForWorkers(children, round, "drained");
        progress(options.cleanup ? "verify_and_cleanup" : "verify");
        Publish(round / "verify");
        WaitForWorkers(children, round, "result");
        for (uint32_t device : devices) {
            auto result = ReadWorkerResult(WorkerPath(round, device, "result"));
            if (!result.verified && error.empty()) error = DeviceName(device) + " did not verify, see " +
                                                           DeviceName(device) + ".log";
            aggregate.seconds = std::max(aggregate.seconds, result.seconds);
            MergeStats(aggregate.stats, std::move(result.stats));
        }
        aggregate.verified = error.empty();
    } catch (const std::exception& failure) {
        error = failure.what();
    }

    const size_t objectBytes = options.layers * std::accumulate(options.regionBytes.begin(),
                                                               options.regionBytes.end(), size_t{0});
    WriteSummary(destination / ("summary-" + std::to_string(repeat) + ".json"), options, batch,
                 repeat, objectBytes, aggregate, error, startNs, devices);
    if (!aggregate.verified) throw std::runtime_error(error);
    Publish(round / "complete");
}

}  // namespace

int RunAllDevices(int argc, char** argv, const Options& options)
{
    const auto devices = ConfiguredDevices(options);
    if (!std::filesystem::create_directories(options.output)) {
        throw std::runtime_error("output directory already exists: " + options.output.string());
    }
    PrintRunOptions(options, devices);
    const auto group = options.output / ".coordination";
    std::filesystem::create_directory(group);
    std::vector<Child> children;
    children.reserve(devices.size());
    bool success = true;
    try {
        for (uint32_t device : devices) children.push_back(Launch(argc, argv, group, options.output, device));
        for (size_t batch : options.batchSizes) {
            for (size_t repeat = 1; repeat <= options.repeats; ++repeat) {
                AggregateRound(options, group, devices, children, batch, repeat);
            }
        }
    } catch (const std::exception& failure) {
        std::cerr << "all_devices: " << failure.what() << '\n';
        // Waiting workers check this file before each shared phase.
        Publish(group / "cancelled");
        success = false;
    }
    for (auto& child : children) {
        CheckExit(child, 0);
        std::cout << DeviceName(child.device) << " exit=" << *child.status << std::endl;
        success &= *child.status == 0;
    }
    return success ? 0 : 1;
}

std::optional<Clock::time_point> BeginMeasurement(const Options& options, size_t batch, size_t repeat)
{
    if (options.workerGroup.empty()) return std::nullopt;
    const auto round = RoundPath(options.workerGroup, batch, repeat);
    CheckCancelled(options.workerGroup);
    Publish(WorkerPath(round, options.device, "ready"));
    const auto startFile = round / "start";
    WaitForRelease(options.workerGroup, startFile);
    uint64_t startNs = 0;
    if (!(std::ifstream(startFile) >> startNs) || startNs == 0) {
        throw std::runtime_error("invalid multi-device measurement start");
    }
    const auto start = Clock::time_point(std::chrono::duration_cast<Clock::duration>(
        std::chrono::nanoseconds(startNs)));
    std::this_thread::sleep_until(start);
    CheckCancelled(options.workerGroup);
    return start;
}

void EndMeasurement(const Options& options, size_t batch, size_t repeat)
{
    if (options.workerGroup.empty()) return;
    const auto round = RoundPath(options.workerGroup, batch, repeat);
    Publish(WorkerPath(round, options.device, "drained"));
    WaitForRelease(options.workerGroup, round / "verify");
}

void PublishWorkerResult(const Options& options, size_t batch, size_t repeat, const WorkerResult& result)
{
    if (options.workerGroup.empty()) return;
    const auto round = RoundPath(options.workerGroup, batch, repeat);
    const auto target = WorkerPath(round, options.device, "result");
    std::filesystem::create_directories(round);
    const auto temporary = TemporaryPath(target);
    WriteWorkerResult(temporary, result);
    std::filesystem::rename(temporary, target);
    if (result.verified) WaitForRelease(options.workerGroup, round / "complete");
}

}  // namespace nids_bench
