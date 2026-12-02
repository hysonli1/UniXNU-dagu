# diag/ — 真机 trace（M1）

放 `GpuTrace` 的真机实现：
- 阶段日志（替代旧的 M2/M3/D1 打印）；
- `DaguTrace` 读取 `dagu-gpu-diag`/`dagu-a650-bp`，产品构建使用 `NullTrace`；
- 断点/注入只在这里，不进 `Power/Smmu/Memory/Gmu`。
