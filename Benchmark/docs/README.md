# NIDS KV benchmark 运行指南

`nids_kv_benchmark` 用 Ascend NPU 测量 NIDS Client SDK 的 PUT、GET 和 EXISTS。工作负载参考 vLLM `feature_nids` 分支的 `od_kv_storage` connector，将每层 K/V 注册为独立 MR。同一个逻辑键包含所有层的 K/V 数据，按层排列存储。单个数据分片最多 128 KiB，`--region-bytes` 中的大小须为 512 B 的倍数。[benchmark 源码](../src/nids_kv_benchmark.cpp)

## 快速开始

构建完成后，在 `LLMTest/Benchmark` 使用已有的 `rdma_example.cfg` 和同目录的 `rdma_endpoint.cfg`。

```bash
export RDMA_KV_CONFIG=/path/to/rdma_example.cfg
./build/nids_kv_benchmark --backend nids --operation get \
  --device all_devices --batch-size 1,4,16 --output results/nids-get-8npu
```

运行必须指定 `--operation` 和一个新目录作为 `--output`。`--backend` 默认是 `nids`，`--deployment-label` 可用于记录部署名称。主配置依次取 `--config`、`RDMA_KV_CONFIG`、当前目录的 `rdma_example.cfg`。端点配置依次取 `--endpoint`、`RDMA_KV_ENDPOINT_CONFIG`、所选主配置同目录的 `rdma_endpoint.cfg`。

`--device all_devices` 按端点配置中的 `dpu_config` 卡号去重，为每张卡并行启动一个进程。配置包含 0–7，且这些 NPU 对当前进程可见时，上述命令运行八卡 GET。每轮等待所有卡完成准备和预热后按同一个单调时钟起点开始测量，排空在途任务后再进行测后校验。GET 会向配置中的 namespace 预写测试键，指定 `--cleanup` 可在校验通过后删除本轮测试键。`--batch-size`、`--inflight-batches` 和 PUT 批数上限均按卡生效。

加 `--workers N` 可按逻辑卡号从小到大选择前 N 张卡。例如 `--device all_devices --workers 4` 用配置中卡号最小的四张卡参加同一轮汇总。省略 `--workers` 时使用配置中的全部卡。`--device 3` 单独运行 3 号卡。`--inflight-batches` 控制每个 worker 内的在飞批数。

`results/nids-get-8npu/batch-1/summary-1.json` 给出八卡在批大小为 1 时第一轮的总吞吐和合并后的延迟分位数。`device-0/` 至 `device-7/` 保存各卡结果，同级的 `device-0.log` 至 `device-7.log` 保存各卡日志。任一卡失败时，命令返回非零退出码。汇总的计时口径见 [结果解读](results.md#多卡汇总)。

## 构建

在 Ascend Linux 主机上，benchmark 构建需要 CANN、CMake ≥ 3.14、支持 C++17 的宿主编译器和已安装的 NIDS SDK。从 `nids_aiv_roce` 源码构建 SDK 时使用 Bisheng。已有 SDK 时，加载 Ascend 环境并将 `NIDS_SDK` 指向相应的安装目录。

```bash
NIDS_SOURCE=/path/to/nids_aiv_roce
NIDS_SDK=/path/to/nids-sdk
source "$NIDS_SOURCE/scripts/env.sh"
bash "$NIDS_SOURCE/scripts/build.sh" --install "$NIDS_SDK"
```

随后在 `LLMTest/Benchmark` 构建 benchmark，并查看命令行帮助。

```bash
cd /path/to/LLMTest/Benchmark
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH="$NIDS_SDK"
cmake --build build -j
export LD_LIBRARY_PATH="$NIDS_SDK/lib:$NIDS_SDK/lib64${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
./build/nids_kv_benchmark --help
```

### 找不到 `rdma-targets.cmake`

如果错误路径是 `nids_aiv_roce/build/rdma-config.cmake`，说明 CMake 选中了 SDK 的构建目录。安装步骤会把 `rdma-targets.cmake` 和安装版 `rdma-config.cmake` 一起放到 SDK 安装前缀的 `lib/cmake/rdma` 或 `lib64/cmake/rdma`。

SDK 已经编译完成时，可以用 CMake 3.15 或更新版本安装现有产物，并覆盖 benchmark 缓存中的 `rdma_DIR`。在 `LLMTest/Benchmark` 目录执行下列命令，沿用上文的 `NIDS_SOURCE` 和 `NIDS_SDK`。

```bash
cmake --install "$NIDS_SOURCE/build" --prefix "$NIDS_SDK"
rdma_package="$NIDS_SDK/lib/cmake/rdma"
if [ -f "$NIDS_SDK/lib64/cmake/rdma/rdma-targets.cmake" ]; then
  rdma_package="$NIDS_SDK/lib64/cmake/rdma"
fi
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -Drdma_DIR="$rdma_package"
cmake --build build -j
```

如果 SDK 还未编译，先按上面的 `scripts/build.sh --install` 步骤构建和安装。配置成功后，`NIDS SDK package` 会显示本次实际使用的目录。

## 真实盘框 GET 批大小扫描

用 NPU 0 从真实盘框读取 KV Cache，对比每批 1、4、16 个逻辑键的吞吐和 p99 延迟。本例固定最多 2 批在飞。每个键包含 4 层数据，每层 K、V 各 128 KiB，因此每键为 1 MiB，分成 8 个 SDK 数据 entry。

准备部署方提供的 `client.cfg` 和 `real-endpoint.cfg`。在 `client.cfg` 中填写分配给本次压测的 `kvnsid`，或用 `--kvnsid` 指定。`real-endpoint.cfg` 中的 `dpu_config[0]` 要包含 NPU 0 的 RoCE 地址、真实盘框的地址和 OOB 端口。`oob_transport` 使用实际部署的建链方式。默认使用 10 B 键，若实际协商为 8 B，增加 `--key-bytes 8`。

使用可写入测试数据的 namespace，将命令中的路径替换成实际路径。`--output` 指向一个尚未创建的目录。

```bash
./build/nids_kv_benchmark \
  --config /path/to/client.cfg \
  --endpoint /path/to/real-endpoint.cfg \
  --deployment-label real-shelf-build123 --device 0 \
  --operation get --batch-size 1,4,16 --inflight-batches 2 \
  --layers 4 --region-bytes 131072,131072 \
  --warmup-seconds 2 --duration-seconds 5 --repeats 1 \
  --cleanup --output results/nids-real-get-sweep
```

每种批大小先预写测试键并读回，随后预热 2 秒、测量 5 秒。停止发批后，程序会等在飞任务收尾。`--cleanup` 在该轮测量及数据校验通过后删除本轮写入的测试键。测量或校验失败时，测试键会保留，`keys.jsonl` 可用于查找计划写入的键。

打开 `results/nids-real-get-sweep/` 下的 `batch-1/summary-1.json`、`batch-4/summary-1.json` 和 `batch-16/summary-1.json`。先确认 `verified` 为 `true`，再比较 `items_per_second`、`effective_gib_per_second` 和 `p99_ms`。如果从 batch 4 增大到 batch 16 后吞吐提升有限而 p99 上升明显，可以围绕 batch 4 增加重复轮次。字段口径、故障定位和 GIDS 对照见 [结果解读](results.md)。

## 用 NIDS 仓内 mock 联调

按 NIDS SDK 仓库的 `server/README.md` 启动仓内 mock，将 `mock-endpoint.cfg` 指向该进程的实际监听地址。下面的 Client 命令使用逐键 EXISTS，验证同一批中的命中和未命中结果。

```bash
./build/nids_kv_benchmark \
  --config /path/to/mock-client.cfg \
  --endpoint /path/to/mock-endpoint.cfg \
  --deployment-label mock-local --device 0 \
  --operation exists-per-key --batch-size 4 --exists-hit-ratio 0.5 \
  --warmup-seconds 0 --duration-seconds 2 --repeats 1 \
  --cleanup --output results/nids-mock-exists
```

mock 结果用于确认 Client 参数、调用路径和输出格式。真实盘框的兼容性、性能和落盘状态分别由实际部署中的运行结果和对端证据确认。

## 测试操作和参数

| 操作 | 计时范围和校验 |
| --- | --- |
| `put` | 为每批生成新键，计时覆盖 `aiv_put_batch` 和同一任务的 `aiv_wait`。测量后读回并校验数据。 |
| `get` | 预写并校验测试数据，预热后重置目标缓冲区。计时覆盖 `aiv_get_batch` 和 `aiv_wait`。每个计时任务均检查完成状态，测量后校验各缓冲区最后一批数据。 |
| `exists-native` | 调用 `aiv_exist_prefix`，校验从批首起连续命中的键数。 |
| `exists-per-key` | 调用 `aiv_exist`，按请求顺序校验每个键的命中状态。 |

默认每批 16 个键、1 批在飞、预热 10 秒、测量 30 秒，每种批大小重复 3 次。PUT 的预热和测量分别受 `--warmup-put-batches` 和 `--max-put-batches` 限制，默认 1 批和 4 批。两种 EXISTS 操作的在飞批数均为 1，默认命中比例为 0.5。完整参数见 `./build/nids_kv_benchmark --help`。

PUT/GET 由单个 Host 线程轮流提交各批分片，按提交顺序等待完成。benchmark 按协商后的并发额度限制在飞 task 的 entry 数。`--wait-mode block` 对应 connector 的设备侧轮询，`--wait-mode noblock` 使用 Host 侧轮询。两种模式都等待业务完成或报错。

需要与指定 vLLM 模型使用相同的 namespace 时，可将 connector 对 `served_model_name` 计算出的 XXH32 值传给 `--kvnsid`。connector 使用的哈希种子为 5381。
