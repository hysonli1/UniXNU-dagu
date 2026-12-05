/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* PM4 编码与轮询/fence 常量（cp/ 三个 TU：A650Cp/A650Ring/A650Submit 共享）。
 * 全部值取自开源 kernel（adreno_pm4types.h / a6xx.xml / a6xx_gpu.c），
 * 与同型机参考实现交叉验证。*/
#ifndef DAGU_GPU_A650_PM4_H
#define DAGU_GPU_A650_PM4_H

#include "GpuTypes.h"

namespace dagu_gpu {

/* ---- PM4 编码（vendor adreno_pm4types.h） ---- */
constexpr UINT32 kCpMemWrite      = 0x3du; /* [addr lo, addr hi, value]，count=3 */
constexpr UINT32 kCpEventWrite    = 0x46u; /* [event, addr lo, addr hi, value]，count=4 */
constexpr UINT32 kCpSetSecureMode = 0x66u; /* [mode: 0=non-secure, 1=secure]，count=1 */
/* CP_INDIRECT_BUFFER = 0x3f，type-7 count=3 = [地址低, 地址高, 长度(dwords)]。
 * 取值依据同型机可真机工作的 NativeAdrenoSubmit.cpp:5-9（真机可用）。 */
constexpr UINT32 kCpIndirectBuffer = 0x3fu;
constexpr UINT32 kIndirectPayload  = 3;
/* a6xx 提交前的 prologue（参考 NativeAdrenoRing.cpp:175-190 的 generation==6 分支）：
 * 三个 CP_EVENT_WRITE(count=1)，分别是 UCHE invalidate、CCU invalidate depth、
 * CCU invalidate color。缺少它时 CP 可能在 IB 之前就停住。 */
constexpr UINT32 kEventUcheInvalidate   = 0x31u;
constexpr UINT32 kEventCcuInvalDepth    = 0x18u;
constexpr UINT32 kEventCcuInvalColor    = 0x19u;
constexpr UINT32 kEventCacheFlush = 0x04u; /* CACHE_FLUSH_TS：写时间戳并刷 cache */
constexpr UINT32 kEventIrq        = (1u << 31);
constexpr UINT32 kFenceOffset     = 4u;    /* memptrs.fence；+0 是 CP 写的 rptr shadow */

/* 20000 * 100 us = 2000 ms (2.0 s) timeout; normal frames complete in ~2 polls (~0.2 ms). */
constexpr UINT32 kPollCount   = 20000;
constexpr UINT32 kPollDelayUs = 100;

/* PM4 type-7 头（三份实现一致：vendor adreno_pm4types.h、上游 adreno_gpu.h、
 * 真机可用的 AdrenoPM4.c）：
 *   bits[13:0]  = payload 词数（**不减 1**）
 *   bit15       = 该字段的偶校验
 *   bits[22:16] = opcode
 *   bit23       = 该字段的偶校验
 *   bits[31:28] = 7（type-7）
 * 例：CP_ME_INIT(0x48, 8 词) = 0x70C80008。
 * 之前写成 `opcode | 7<<28 | (words-1)<<16`，CP 会解出 opcode=0x07、count=0x48=72，
 * 于是一直等后续数据、rptr 不动也不报错——正是我们看到的"CP 不消费 ring"。 */
inline UINT32 Pm4Type7(UINT32 opcode, UINT32 payload_words)
{
    /* 奇校验：字段里 1 的个数为**偶数**时把校验位置 1，使总数变奇。
     * 用 CP_ME_INIT(0x48, 8 词) 反推验证：count=8(popcount 1) → bit15=0；
     * opcode=0x48(popcount 2) → bit23=1；结果 0x70C80008 ✓ */
    const UINT32 count = payload_words & 0x3fffu;
    const UINT32 op = opcode & 0x7fu;
    UINT32 hdr = 0x70000000u | count | (op << 16);
    UINT32 c = count, cbits = 0;
    while (c) { cbits += c & 1u; c >>= 1; }
    if ((cbits & 1u) == 0u) hdr |= (1u << 15);
    UINT32 o = op, obits = 0;
    while (o) { obits += o & 1u; o >>= 1; }
    if ((obits & 1u) == 0u) hdr |= (1u << 23);
    return hdr;
}

/* PM4 type-4（写寄存器）头，与 Pm4Type7 同一套校验方式（取自 tb371fc 真机跑过的
 * AdrenoPM4/AdrenoPM4.c:15-23 AdrenoPM4Type4）：
 *   bits[6:0]   = 数据词数（**不减 1**）
 *   bit7        = 该字段的偶校验
 *   bits[25:8]  = 寄存器 dword 序号（最多 0x3FFFF）
 *   bit27       = 该字段的偶校验
 *   bits[31:28] = 4
 * 例：CP_SCRATCH(2)=0x885 写 1 词：count=1(popcount 1) → bit7=0；
 * reg=0x885(bit0=bit2=bit7=bit11=1, 偶数个) → bit27=1 → 0x48088501。
 * 备用参照：参考实现同样用 AdrenoPM4Type4(A650_REG_CP_SCRATCH_2, 1u, ..)
 * 写同一个寄存器（J716fA650Cp.c:464、J716fA650Ring.cpp:216）。 */
inline UINT32 Pm4Type4(UINT32 reg, UINT32 data_words)
{
    UINT32 hdr = 0x40000000u | (data_words & 0x7fu) | ((reg & 0x3ffffu) << 8);
    UINT32 c = data_words & 0x7fu, cbits = 0;
    while (c) { cbits += c & 1u; c >>= 1; }
    if ((cbits & 1u) == 0u) hdr |= (1u << 7);
    UINT32 r = reg & 0x3ffffu, rbits = 0;
    while (r) { rbits += r & 1u; r >>= 1; }
    if ((rbits & 1u) == 0u) hdr |= (1u << 27);
    return hdr;
}

} // namespace dagu_gpu
#endif
