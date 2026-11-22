# Adreno650/ — 文件骨架索引

> 2026-11-22。**本目录是空壳（skeleton），不是能跑的驱动。** 这里没有一行硬件访问。
> 依据：`plans/GPU/ADRENO650-DESIGN.md`（官方 A740 的结构/接口契约/23 条缺口 §3.8）、
> `plans/GPU/IMPLEMENTATION.md`（分层 §二、档位阶梯 §八）、`plans/GPU/VENDOR-A650.md`（厂商常量）、
> 参考实现 `mirror/refs/UniXNU-Adreno740/`。

## 1. 每个文件的职责 + 在启动流程里的位置

启动流程按 `ADRENO650-DESIGN.md §2` 的 9 段（对应官方 `NativeAdrenoService.cpp:207-535`）。

| 文件 | 对应官方 | 在启动流程中的位置 | 当前状态 |
|---|---|---|---|
| `Adreno650Service.cpp` | `NativeAdrenoService.cpp` | 门面：`probe`→`start`（9 段全在这里串）→`stop`→`newUserClient` | 空壳：`start` 恒 false，不 map、不读寄存器 |
| `Adreno650Publish.cpp` | `NativeAdrenoPublish.cpp` | 段 9 末尾 `registerService`（`:534`）与前端的 12 个 C 符号 | 空壳：12 个符号恒失败，无 ABI |
| `Adreno650Ring.cpp` | `NativeAdrenoRing.cpp` | 段 8（`:429-473`）建 ring/fence/SQE 三块内存后 attach；第一条命令的载体 | 空壳：无内存、无 WPTR/RPTR |
| `Adreno650CpInit.cpp` | `NativeAdrenoCpInit.cpp` | 段 9 第 49 步（`:488`）：写 `CP_SQE_INSTR_BASE` → `CP_THREAD_CONTROL` → `CP_ME_INIT 0x48` | 空壳：只落常量与契约 |
| `Adreno650Submit.cpp` | `NativeAdrenoSubmit.cpp` | 段 9 第 53-54 步（`:503-506`）建对象并 `attach(vm,ring)`；此后第一条命令走它 | 空壳：无队列、无 fence |
| `Adreno650Vm.cpp` | `NativeAdrenoVm.cpp` | 段 8 之前：ring/fence/SQE 要先有 IOVA（`:429-473`） | 空壳：不建页表、不写 TTBR |
| `Adreno650Memory.cpp` | `NativeAdrenoMemory.cpp` | 段 8 的 SQE/ring/fence 三块内存；段 9 的 pwrup 页（`:475-482`） | 空壳：不分配 DMA |
| `Adreno650Irq.cpp` | `NativeAdrenoIrq.cpp` | 段 9 第 51-52 步（`:496-497`）：`attach` + `programMask` | 空壳：**一个中断都不注册** |
| `Adreno650HwRegs.h` | `NativeAdrenoPwrupRegs.h`（放大器） | 全局数据：hw init、CP、GMU、CP_PROTECT 的偏移表 | **真实数据**，见 §3 |
| `INDEX.md` | — | 本文件 | — |

要点：**`NativeAdrenoGpuContext`（286 行）没有对应文件**。A650 的 SQE/ring/memptrs/pwrup/scratch
固定 IOVA（`NativeAdrenoGpuContext.h:17-32`）是 A740 专属，A650 要不要照用取决于
DTS/iommu 口径（`ADRENO650-DESIGN.md §3.8` 第 8 条），所以先不建这个文件、也不假装有。

## 2. 空壳纪律（审阅时按这三条查）

1. **每个函数只有两句**：一行 `DAGU-ADRENO: <模块>: <函数> ...` 日志 + `return kIOReturnUnsupported` / `NULL` / `false` / `0`。
2. **零硬件动作**：不读不写寄存器、不 `IODeviceMemory::map`、不分配 DMA、不
   `registerInterrupt`、不 publish cache、不 spin。全目录搜不到写寄存器的调用点（见 §4）。
3. **失败是设计，不是 TODO**：`start` 返回 false，因此 IOKit 不会发布设备，
   不会出现"设备在册但无法执行"的中间态（官方 `NativeAdrenoService.cpp:2-11` 的同一理由）。

## 3. `Adreno650HwRegs.h` 的数据账

| 来源 | 条数 | 说明 |
|---|---|---|
| §3.2 a6xx_start 寄存器偏移 | **40** | 38 条 A650 会写 + 2 条 A612 专用（`0x7FB`/`0x10`，标注不写） |
| §3.3 GMU 寄存器偏移 | **104** | VENDOR 表列 108 行，其中 4 条与 §3.2 同名同值，改为注释不重复 define |
| **寄存器 `#define` 合计** | **144** | 全部带 `VENDOR-A650.md:行号` |
| §3.2.3 CP_PROTECT 区间 | **33** | `kA650ProtectRanges[]`，slot 0..32 与 47 |
| §3.2.2 GBIF 表 | **5** | 名字与值齐全，**偏移是 TODO** |
| §3.2.1 hwcg 表 | 2/49 | 只抄到表首表尾端点 |
| §3.1 core 参数 | 13 | gmem 1152 KiB、busy_mask、hang_detect、3 个固件名等 |

**留 TODO 的 4 处（VENDOR-A650.md 里没有，不编）**：

- `TODO-REG`：`A6XX_CP_CHICKEN_DBG` 偏移（`VENDOR-A650.md:332` 写的是 `—`）。
- `TODO-HWCG`：`a650_hwcg_regs` 49 条里的 47 条（`VENDOR-A650.md:345` 只给了端点）。
- `TODO-GBIF`：`a650_gbif_regs` 5 条的寄存器偏移（`:347-355` 只有名字和值）。
- `TODO-UNIT`：§3.2 偏移的单位未逐条声明（§3.3 明写 dword，`:385`）；实现前先核对。

## 4. 状态自检（可复现）

```bash
cd mirror/macos/UniXNU-dagu/package/Adreno650
grep -n "DAGU-ADRENO" *.cpp | wc -l          # 每个函数一行日志
grep -nE "IODeviceMemory|registerInterrupt|IOBufferMemoryDescriptor|::map\(" *.cpp
grep -n "VENDOR-A650.md:" Adreno650HwRegs.h | wc -l
grep -n "TODO-" Adreno650HwRegs.h
```
第 2 条只应命中注释里的类型名引用（`Adreno650Memory.cpp` 的返回类型声明），
不应出现任何实际调用。

## 5. 下一步（顺序不能颠倒）

1. **M1**：`Adreno650Service::start` 打印 provider 属性（仍不读寄存器）。现有 M1 骨架在
   `package/A650/DaguA650Platform.cpp` 的 `DaguAdrenoService`，接管时整体搬过来。
2. **M3-M4**：补 `package/A650` 的 kit 契约（`IMPLEMENTATION.md §0.1` 的 11 条），
   先把 `A650GmuColdStart` 接上（现在只调了 `LoadAndStartHfi`）。
3. **M5** 之后才有资格谈本目录：`Memory`→`Vm`→`Ring`→`CpInit`→`Irq`→`Submit`→`Publish`，
   每一步单独一档 `dagu-adreno=<level>`、单独一张镜像（`IMPLEMENTATION.md §八`：写操作一次只放一档）。
4. 补齐 §3 的 4 处 TODO，并把 `hswcg/gbif/protect` 三张表按厂商源码逐条取全。
5. 建 wire ABI（对应 `NativeAdrenoABI.h` 的 18 个 method，`DESIGN §3.8` 第 12 条）后再改 `Publish`。

## 6. 还缺的东西（本目录之外）

- **没有 build recipe**：`board.toml`/构建脚本里还没有编译 `Adreno650/*.cpp` 的条目，
  所以这批文件目前不参与任何构建（`IMPLEMENTATION.md` 里 `drivers/Adreno650/` 是阶段 1 的产物）。
- **没有 `Info.plist`**（`IOProbeScore`/`IOClass` 匹配项）——M1 用的是直接实例化，不是匹配。
- **没有 `NativeAdrenoGpuContext` 等价物**，见 §1 末尾。
