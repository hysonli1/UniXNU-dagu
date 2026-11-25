# GPU 现状归档（2026-11-25 冻结）

> 这是 GPU 工作的**入口文档**。要接手先读这一页，需要细节再跳 `05-FINDINGS-20261124.md`（308 行，v23→v71 全部实验）。

## 一句话

**GPU 硬件是好的；卡在 GPU SMMU 的数据通路上——它在 XNU 之前就已经不工作，剩下的一步在安全侧（TZ/PIL），AP 侧无法完成。GPU 工作在此冻结，转做显示与用户态。**

## 已证明的事实

| # | 事实 | 证据 |
|---|---|---|
| 1 | Android/HyperOS 下 GPU 完全正常 | `Adreno650v3`、670→305→400 MHz 变频、`gpu_busy 22%→68%` |
| 2 | **UEFI 阶段**（我们一行 SMMU 代码都没跑）它就已经不工作 | v69：CX 上电后 TBU ECATS 跑满 100000 次超时 |
| 3 | GMU 的第一笔外部写在任何配置下都不完成，也不报错 | v43–v49：TRANS / FAULT / BYPASS+物理地址，`bc` 恒为 `0xA1` |
| 4 | XBL/ABL 不碰这块 SMMU | 二进制搜 `0x3da0000`/`0x3dc5000` 零命中；只登记 apps-smmu `0x15000000` |
| 5 | SMMU 全局态是引导器留的，且各次启动一致 | `sCR0=0x00260406`、`sACR=0x1C`，冷/热启动都一样 |
| 6 | 流表/CB 是未初始化 SRAM（`qcom,skip-init` 下正常） | v64/v65：同启动内读数稳定、跨启动变化 |

## 已排除（每一条都上机验证过）

SID 选择（5 / 4 / DT 全部 / 128 条全路由）· S2CR 三种类型（TRANS / FAULT / 未匹配 bypass）·
TCU 全局 TLB 失效 · TBU halt-resume 与 `CB_RESUME=TERMINATE` · CB `ACTLR=0x32b` ·
`sCR0` 全部位（含 `SHCFG=NSH`、VMIDPNE、PTM）· SMMU fault 中断开关 · 页表 `Privileged`/`Execute` ·
绕过翻译的物理 DMA · 微固件的写缓冲与屏障 · RSC/PDC ucode · AHB fence · CX 电源与 GMU 时钟

## 结论与责任边界

> 这块 SMMU 需要**安全侧（TZ/PIL）**先做一步初始化。Android 的日志点名了两处我们够不到的东西：
> `IDR0.CTTW overridden by FW configuration`、`non-coherent table walk`，以及通过 `subsys-pil-tz` 加载的 GPU secure 固件 `a650_zap`。
> AP 侧（UEFI + XNU）把它拉起来的尝试已经穷尽。

## 代码现状（哪些是诊断、默认值是什么）

| 位置 | 内容 |
|---|---|
| `package/A650/A650Gmu.*` | 上游 kit（`UniXNU-sm8250-common` rev a67a9bf）的移植副本，冷启动序列 |
| `package/A650/A650GmuPower.*` | 上电/时钟/GDSC（含 `gpu_cc_hlos1_vote_gpu_smmu_clk`） |
| `package/A650/DaguA650Platform.cpp` | 平台层：窗口、内存、SMMU 建表与编程、以及**全部诊断探针** |
| `package/A650/DaguA650GmuEntry.c` | boot-arg 解析 |

诊断开关（都在 `board.toml` 的 kernel_args 里）：

| 参数 | 作用 |
|---|---|
| `dagu-a650=3` | 跑 GMU 冷启动（0=关、1=只打印、2=加入口地址） |
| `dagu-a650-stub=2` | **微固件 oracle**（`0`=真固件、`1`=4 字节桩、`2`=自写微固件）。真固件在 SMMU 不可用时会冻机，所以默认用 `2` |
| `dagu-a650-fault=1` | 流表用 S2CR TYPE=FAULT（M0 实验用） |
| `dagu-a650-bypass=1` | 未匹配流 + 微固件写物理地址（M0 实验用） |
| `dagu-a650-dump=1` | 只读 dump 引导器留下的 SMMU 状态后返回 |

## 怎么继续（如果以后回来）

1. 读 `05-FINDINGS-20261124.md` 的第十、十一节，跳过前面已被推翻的中间结论。
2. 下一步是**安全侧**：反汇编 `hyp.mbn`/`tz.mbn` 找 GPU SMMU 初始化；或找到 TZ 对 `IOMMU_SECURE_CFG` 的处理。
3. 复现任何一次实验：选对应 `dagu-measured/images/boot-v*.img` 刷入即可；`boot-v64`/`v69` 是信息量最大的两个。
4. 微固件 oracle 的用法见 `05-FINDINGS` 第五节——它能把"没跑 / 跑挂 / 出错跳转"分开，是这套硬件上最好用的诊断工具。

## 相关提交

`dac81c0` UEFI 探针 · `3cca440` sCR0 位 · `17c2af7` 移除临时 UEFI 探针 ·
`caae246` / `d46ed84` / `cc9271c` 文档
