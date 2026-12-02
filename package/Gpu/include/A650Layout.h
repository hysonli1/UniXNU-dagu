/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* GPU 地址空间布局（IOVA）与区域大小。
 *
 * 收敛原因：这些 IOVA 原先散落在 cp/、gmu/、memory/ 三处各自硬编码，
 * 改一处忘另一处就会造成"映射与使用者不一致"（真机上表现为设备访问未映射
 * 地址、总线挂死）。所有 GPU 侧 IOVA 只在本文件定义。
 *
 * 取值依据：
 *  - GMU 四区（icache/dummy/log/hfi）与 kit `A650GmuRegions.c`、同型机
 *    `GpuProbe.cpp` 一致；
 *  - CP 四块放在 L1[1]（0x4000_0000..0x7FFF_FFFF）：真机证明这一段可翻译
 *    （GMU 的 0x6000_0000 一直工作），而原 0x0200_0000（L1[0]）在 CP 取指时
 *    报 permission fault。
 *  - icache 必须覆盖 [0x4000, 0x1000000)：固件 `far=0xa4a1e0` 落在其中，
 *    早前 0x200000 的过小映射是 `fw_init=0x0` 的直接原因。
 */
#ifndef DAGU_GPU_A650_LAYOUT_H
#define DAGU_GPU_A650_LAYOUT_H
#include "GpuTypes.h"

namespace dagu_gpu {
namespace layout {

/* ---- GMU 内存四区（GPU VA，CM3 通过 SMMU 访问） ---- */
constexpr UINT64 kIcacheIova = 0x00004000ull;
constexpr BYTES  kIcacheBytes = 0xFFC000;      /* 16 MiB - 16 KiB，覆盖到 0x1000000 */
constexpr UINT64 kDummyIova  = 0x60000000ull;
constexpr UINT64 kLogIova    = 0x60004000ull;
constexpr UINT64 kHfiIova    = 0x60008000ull;
constexpr BYTES  kGmuRegionBytes = 0x4000;

/* ---- CP 缓冲（GPU VA） ---- */
constexpr UINT64 kSqeIova     = 0x61000000ull;
constexpr BYTES  kSqeBytes    = 0x13000;       /* 31628 B 微码上取整到 4 KiB 边界 */
constexpr UINT64 kRingIova    = 0x62000000ull;
constexpr BYTES  kRingBytes   = 0x8000;        /* 32 KiB ring */
constexpr UINT64 kMemptrsIova = 0x63000000ull;
constexpr BYTES  kMemptrsBytes = 0x1000;
constexpr UINT64 kScratchIova = 0x64000000ull;
constexpr BYTES  kScratchBytes = 0x1000;

} // namespace layout
} // namespace dagu_gpu
#endif
