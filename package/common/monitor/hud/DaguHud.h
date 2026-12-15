/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Monitor HUD（DaguMonitor v2 hud/）：内核合成的 GOP 扫描输出叠加条。
 *
 * 与 v1 的区别：不再依赖 160 B 快照结构体，改为**通过注册中心**按需读
 * sys.uptime_ms / cpu.<N>.mhz / gpu.* / disp.* / bl.* / mem.* 这些节点；哪个驱动没起
 * 来，对应节点就不存在，读数按 0 处理，HUD 永远能画。
 *
 * 约束：整数运算（-mgeneral-regs-only，禁浮点）、无堆、0 静态构造器、`dagu_hud_*` C ABI
 * 名称不变（package/Display/DaguDisplayGlue.cpp 以弱符号调用，零破坏）。
 */
#ifndef DAGU_HUD_H
#define DAGU_HUD_H

#include "types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum DaguHudPos {
    DAGU_HUD_POS_TL = 0u,
    DAGU_HUD_POS_TR = 1u,
    DAGU_HUD_POS_BL = 2u,
    DAGU_HUD_POS_BR = 3u
} DaguHudPos;

typedef VOID (*DaguHudOutFn)(VOID *ctx, const CHAR8 *str);

/* 读 boot-args（dagu-hud=1、dagu-hud-pos=0..3）并打开 CORE_MONITOR 日志掩码。幂等。 */
VOID dagu_hud_init(VOID);

VOID dagu_hud_set_enabled(UINT32 enabled);
UINT32 dagu_hud_is_enabled(VOID);

VOID dagu_hud_set_pos(UINT32 pos);
UINT32 dagu_hud_get_pos(VOID);

/* 记录当前 GOP framebuffer，使 hud.on / hud.pos 能立刻在静止桌面上重画。 */
VOID dagu_hud_register_fb(volatile UINT8 *fb, UINT32 width, UINT32 height, UINT32 stride,
                          UINT64 len);

/* 每帧钩子（GOP 拷贝完成后调用）：先问 sys.uptime_ms 判断是否到期，再按需采样 + 贴图。
 * 关闭状态是一条 relaxed 原子读。 */
VOID dagu_hud_on_frame(volatile UINT8 *fb, UINT32 width, UINT32 height, UINT32 stride, UINT64 len);

/* 立刻采样一次并画到已注册的 fb（hud.on / hud.pos 的即时反馈路径）。 */
VOID dagu_hud_render(VOID);

/* 同 dagu_hud_render，但只在已启用时动作。 */
VOID dagu_hud_force_draw(VOID);

/* 清空差分基线（换模式或单测复用）。 */
VOID dagu_hud_reset_metrics(VOID);

/* `hud.*` 命令：hud.on | hud.off | hud.pos <tl|tr|bl|br> | hud.status | hud.help */
BOOL dagu_hud_handle_command(const CHAR8 *raw, DaguHudOutFn out, VOID *ctx);

/* 最近一次渲染的整数指标（诊断 / 单测）。 */
VOID dagu_hud_get_last_metrics(UINT32 *fps10, UINT32 *copyMs10, UINT32 *gpuBusyPct, UINT32 *freeMb,
                               UINT32 *blPct);

#ifdef __cplusplus
}
#endif

#endif /* DAGU_HUD_H */
