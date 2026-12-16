/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* 出口日志分级策略：把「预期内的高频噪声」和「真错误」分开。
 *
 * v108 真机 klog（7,306 行）里 4,256 行（58.3% 行数）是同一件事：正常渲染时
 * 客户端每帧用 WaitFence(timeout_ns = 0) 轮询一次 fence，fence 还没 retire 就返回
 * kIOReturnTimeout。这不是错误——vkWaitForFences(0) 的语义就是「查一次」；但
 * run()/externalMethod() 的出口日志把它当失败，每次轮询打 3–4 行 WARN/ERROR
 * （外加 raw dump），把真正的错误彻底淹没。
 *
 * 这里只回答一个问题：**这一次调用是不是「纯非阻塞 fence 轮询返回超时」**。
 * 是 → 出口日志降到 LOG_DEBUG（默认级别下完全不出现）；不是 → 调用方保持原级别
 * 完整打印。判定放在独立头文件里（不依赖 IOKit），host 单测可直接覆盖分类边界。
 */
#ifndef DAGU_GPU_A650_LOG_POLICY_H
#define DAGU_GPU_A650_LOG_POLICY_H
#include "GpuTypes.h"
#include "A650Abi.h"

namespace dagu_gpu {

/* 隧道协议魔数：structureInput 前 8 字节 = {kTunnelMagic, 方法号}（见 runInner
 * 的注释）。selector 0 是复用入口，真方法号在**第二个** u32 里。 */
constexpr UINT32 kTunnelMagic = 0x4e544e4cu;   /* 'NTNL' */

/* IOKit kIOReturnTimeout 的数值（0xe00002d6）。host 单测没有 IOReturn.h，所以在
 * 这里固定；A650UserClient.cpp 用 static_assert 把它和内核的 kIOReturnTimeout 对齐。 */
constexpr UINT32 kIOReturnTimeoutValue = 0xe00002d6u;

/* 分类：这一次调用是否「纯非阻塞 fence 轮询、且只等到 Timeout」。
 *
 * 四个条件必须同时成立，缺一不可：
 *   1. 返回码正好是 kIOReturnTimeout（Busy/Error/BadArgument/其他一律 false）；
 *   2. 有效方法号是 kMethodWaitFence（selector 0 的隧道按第二个 u32 解包）；
 *   3. 输入长度与 DAGU_ABI_IN 的严格口径一致（直接调用 = sizeof(abi::WaitFence)，
 *      隧道调用再加 8 字节头）——长度不对是 ABI 问题，不许静音；
 *   4. 输入里的 timeout_ns == 0（只查一次、不睡眠，纯轮询）。
 *
 * timeout_ns > 0 表示「真的阻塞等 fence」：等不到是严重问题（GPU 可能挂死），
 * 必须保持 WARN/ERROR 完整打印——降噪绝不允许吃掉它。
 */
inline BOOL IsPureWaitFencePoll(UINT32 method, const void *input, UINTN inputSize, UINT32 ret)
{
    if (ret != kIOReturnTimeoutValue) return false;

    const void *record = nullptr;
    if (method == abi::kMethodWaitFence) {
        if (!input || inputSize != sizeof(abi::WaitFence)) return false;
        record = input;
    } else if (method == 0u) {
        /* 只有 selector 0 带隧道头；解包后的记录长度必须正好是 WaitFence。 */
        if (!input || inputSize != 8u + sizeof(abi::WaitFence)) return false;
        UINT32 header[2] = { 0u, 0u };
        __builtin_memcpy(header, input, sizeof header);
        if (header[0] != kTunnelMagic || header[1] != abi::kMethodWaitFence) return false;
        record = static_cast<const UINT8 *>(input) + 8;
    } else {
        return false;
    }

    abi::WaitFence wait{};
    __builtin_memcpy(&wait, record, sizeof wait);
    return wait.timeout_ns == 0u;
}

} // namespace dagu_gpu
#endif /* DAGU_GPU_A650_LOG_POLICY_H */
