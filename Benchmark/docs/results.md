# NIDS Benchmark 结果解读

每次运行生成一个独立的结果目录。测量中断时，保留已生成的文件和 Client 日志，便于确认失败发生在哪个阶段。

| 文件 | 内容 |
| --- | --- |
| `config.json` | 操作、部署标签、配置文件路径、Client PID、NPU、namespace、对象布局、配置的 endpoint 和建链后可读的流控上限。 |
| `keys.jsonl` | 预填充、预热和测量阶段计划写入的键。`low` 和 `high` 是十进制字符串，保留原始键位。提前结束时，部分计划写入可能尚未提交或仅写入部分数据。 |
| `batch-<N>/summary-<R>.json` | 每批 `N` 个逻辑键的第 `R` 轮汇总，轮次从 1 开始。 |
| `batch-<N>/samples-<R>.jsonl` | 每个预热或测量批次的时间、SDK 调用、结果和错误。`batch` 是各阶段从 0 开始的序号。 |

## 控制台进度

启动时，控制台显示最终生效的操作、设备编号、每卡在飞批数、对象布局、预热及测量参数，以及主配置、端点配置和输出的路径。

每个批大小和轮次依次显示准备与预热、开始测量、校验与清理的进度。benchmark 在计时窗口之外输出进度。该轮结束时，控制台显示成功和失败批数、逻辑键数/s、逻辑 GiB/s、p50/p95/p99 延迟、校验状态和汇总文件路径。

多卡模式下，控制台显示组进度和组汇总。每卡的详细进度、建链后实际使用的 QP 数和流控上限可在相应的 `device-<ID>.log` 中查看。

## 判断一轮是否有效

先看 `verified`。它为 `true` 时，这轮已完成测量，且相应的数据校验和已启用的清理通过。`failed_batches` 统计测量窗口内的失败批次。预填充、预热、读回或清理失败时，`failed_batches` 可能仍为 0，此时以 `verified` 和 `error` 为准。PUT 会读回测量阶段成功写入的数据。GET 检查所有测量任务的完成状态，并逐字节校验各缓冲区最后一批数据。真实盘框的持久化状态需要结合实际对端证据确认。

## 读取吞吐和延迟

| 字段 | 统计口径 |
| --- | --- |
| `elapsed_seconds` | 实际测量窗口时长，包含已发批次的收尾。建链、预填充、预热、窗口外校验和清理分别执行。受 PUT 批数上限约束时，测量可以提前结束。 |
| `items_per_second` | `successful_items / elapsed_seconds`，单位为逻辑键每秒。每批 `batch_size` 个键，同一个键的所有层和分片仍计为一个逻辑键。 |
| `effective_gib_per_second` | PUT/GET 的 `items_per_second × object_bytes / 2^30`。EXISTS 的该值为 0，使用键数/s 和延迟比较。测量链路带宽或介质吞吐时，使用对应设备或实际对端的计数器。 |
| `p50_ms`、`p95_ms`、`p99_ms` | 成功逻辑批次的延迟分位数，单位为毫秒。无成功样本时为 `null`。PUT/GET 包含该批的分片提交、等待及批次间交错产生的等待时间。EXISTS 采用同步 SDK 调用的耗时。 |
| `sdk_calls`、`request_entries` | 成功测量批次的 SDK 调用总数和提交的 entry 数。PUT/GET 的调用包含 submit 和 wait，entry 是数据分片。EXISTS 的 entry 是查询键。SDK 会按路由和协商能力再处理 wire 请求。 |

`samples-<R>.jsonl` 中的 `submit_ns`、`wait_ns` 分别累计每批 SDK 提交和等待调用的耗时，`latency_ns` 给出该批的整体计时。`start_ns` 相对该批所在窗口的起点。比较时选取 `phase` 为 `measurement` 的记录。

在安装了 `jq` 的环境中，用以下命令读取各批大小的吞吐和尾延迟。输出目录与 [运行指南](README.md) 一致。

```bash
jq -s -r '
  (["batch_size", "repeat", "verified", "successful_batches", "keys/s", "GiB/s", "p99_ms"] | @tsv),
  (sort_by(.batch_size, .repeat)[] | [
    .batch_size, .repeat, .verified, .successful_batches,
    .items_per_second, .effective_gib_per_second, .p99_ms
  ] | @tsv)
' results/nids-real-get-sweep/batch-*/summary-*.json
```

先选 `verified=true` 的轮次，并核对成功批次数。样本数较少时，p99 可能直接取该轮最大批延迟。比较不同批大小时固定对象布局、在飞批数和 wait mode。如果更大的批次只带来少量吞吐增益，却明显抬高 p99，可以选延迟更低的批大小做重复验证。

## 多卡汇总

使用 `--device all_devices` 时，每个批大小和轮次共有一个测量起点。所有卡完成准备和预热后按该起点开始测量，排空在途任务后再进行测后校验和清理。worker 等待阶段放行的超时为 160 秒。组汇总写在输出根目录的 `batch-<N>/summary-<R>.json`，各卡的对应汇总和样本保存在 `device-<ID>/batch-<N>/`。

组汇总的 `elapsed_seconds` 从公共测量起点算到最后一张卡排空在途任务。`items_per_second` 是各卡成功逻辑键数之和除以这个共同用时，PUT/GET 再按对象大小换算为 `effective_gib_per_second`。`p50_ms`、`p95_ms` 和 `p99_ms` 由各卡所有成功测量批次的延迟样本统一计算。仅当参与该轮的所有卡均通过测量和校验时，汇总的 `verified` 才为 `true`。

## 对照 GIDS 结果

GIDS 附件 `benchmark(1).py` 的多卡用法是每张 GPU 启动一个 worker，通过 `--workers` 指定进程数、`--worker-id` 区分进程，并共用 `--barrier-dir`。每轮在准备、预热完成后先等所有 worker 到齐，以最后到达时间加 500 ms 作为放行时刻。测量结束后再次同步，然后执行测后校验。附件的输出粒度为逐 worker，每轮汇总记录 `measurement_start_monotonic_ns`。NIDS 的 `--device all_devices` 负责启动各卡进程并生成组汇总。

1. 对齐逻辑对象大小、层数、每层 region 大小、键数、在飞批数、预热和测量窗口。PUT 还要对齐写入批数上限及实际时长。GIDS 的 78 层配置可映射为 NIDS 的 `--layers 78`，以 `probe_mooncake.py` 中的 `KV_BYTES` 和向上按 512 B 对齐后的 `INDEX_BYTES` 设置 `--region-bytes`。
2. 统一 GiB/s 的字节口径。NIDS 的 `object_bytes` 是层数乘以各 region 的配置字节之和。若 GIDS 的 `OBJECT_BYTES` 按对齐前字节统计，可以用双方的 `items_per_second` 乘以相同的逻辑对象字节数重新计算。
3. 对齐查询语义和命中比例。`exists-native` 返回连续命中前缀长度，`exists-per-key` 返回每个键的命中状态。NIDS 原生逐键结果由一次批量调用返回，GIDS 参考脚本逐个发起查询。记录这个调用差异，并结合 p99 和键数/s 解读。
4. 记录 Client SDK、部署版本、实际 endpoint 和测试时段。NIDS 仓内 mock 的结果代表该 mock 部署。真实盘框的缓存命中层和介质归因由实际对端日志或计数器验证。

## 定位异常批次

1. 用 `config.json` 的 `endpoints`、`pid` 和 `device` 定位 Client 日志。建链异常时对照实际 endpoint 上的 `CONN_REQ/CONN_RSP` 和鉴权协商日志。`key_bytes` 是压测使用的键宽，协商结果以 SDK 日志为准。
2. 从汇总的 `error` 区分预填充、预热、测量、读回和清理问题。测量失败时，用 `samples-<R>.jsonl` 的 `phase`、`batch`、`slot`、`first_task_id` 和 `error` 找到相关请求。一个逻辑批次可对应多个任务。EXISTS 由 SDK 管理查询，样本的 `first_task_id` 为 0。
3. 在 Client 日志中找到失败任务对应的 peer、QP 和 CQE 的 CID，再按实际 endpoint、时间和 CID 对照真实对端日志。排查 PUT 键时，可用批大小、轮次、阶段和批次序号关联 `keys.jsonl`。协商与数据面排查字段见 NIDS SDK 仓库的 `docs/guide/troubleshooting.md`。
