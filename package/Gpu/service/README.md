# service/ — IOKit 外壳（M4）

只放 `Adreno650GpuService : IOService, GpuService`：
- `probe/start/stop/newUserClient` 委托给 `core/GpuDevice`；
- 不直接碰寄存器，不持有全局状态；
- 仅内核编译，不进入 host 测试。

M4 之前保持空目录。
