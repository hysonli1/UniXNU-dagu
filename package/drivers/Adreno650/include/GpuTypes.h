/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* GPU rewrite, M0: shared types. Host-buildable, no IOKit. */
#ifndef DAGU_GPU_TYPES_H
#define DAGU_GPU_TYPES_H
#include "types.h"

namespace dagu_gpu {

/* Hardware windows, numbered exactly like the A650 kit's A650GpuWin* so one
 * A650GpuIo callback table serves both the power kit and the GMU kit. */
enum class Window : UINT32 {
    GccGpu = 0, GccVote, Gpucc, Smmu, Gpu, Gmu, Rscc, Pdc,
    Tcu, Tbu0, Tbu1, PdcSeq,   /* M3/M4 额外窗口 */
    Count
};

enum class Phase : UINT32 { Probe = 0, Init, Start };

enum class Result : INT32 {
    Ok = 0,
    Argument,
    MapFailed,
    PowerFailed,
    ClockFailed,
    SmmuFailed,
    MemoryFailed,
    FirmwareFailed,
    HfiFailed,
    GxFailed,
    PublishFailed,
    Timeout,
    Fault,        /* 硬件报告故障（RBBM/CP 错误位） */
    Unsupported,
    Skipped,      /* dry-run: stage visited, not executed */
    Busy,         /* 目标仍被占用（例如 BO 还有存活的用户映射），需稍后重试 */
};

inline const CHAR8 *ResultName(Result r)
{
    switch (r) {
    case Result::Ok: return "Ok";
    case Result::Argument: return "Argument";
    case Result::MapFailed: return "MapFailed";
    case Result::PowerFailed: return "PowerFailed";
    case Result::ClockFailed: return "ClockFailed";
    case Result::SmmuFailed: return "SmmuFailed";
    case Result::MemoryFailed: return "MemoryFailed";
    case Result::FirmwareFailed: return "FirmwareFailed";
    case Result::HfiFailed: return "HfiFailed";
    case Result::GxFailed: return "GxFailed";
    case Result::PublishFailed: return "PublishFailed";
    case Result::Timeout: return "Timeout";
    case Result::Fault: return "Fault";
    case Result::Unsupported: return "Unsupported";
    case Result::Skipped: return "Skipped";
    case Result::Busy: return "Busy";
    }
    return "?";
}

} // namespace dagu_gpu
#endif
