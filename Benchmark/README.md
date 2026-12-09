# NIDS KV Benchmark

独立的 Ascend NPU benchmark，使用已安装的 NIDS C++ SDK，沿用 vLLM connector 的按层 KV 布局。支持批量 PUT、GET、前缀 EXISTS 和逐键 EXISTS，输出逐批 JSONL 和每轮汇总。

- [运行指南](docs/README.md)包含构建步骤、真实盘框 GET 批大小扫描和仓内 mock 联调示例。
- [结果解读](docs/results.md)包含统计口径、GIDS 对照和异常批次定位方法。
