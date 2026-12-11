/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* 服务层诊断助手（方法名/返回码名/方法集/连接取证表）。
 * SK-02 从 service/A650Accelerator.cpp 原样搬移，未改任何行为。 */
#include "A650Diag.h"

#ifdef DAGU_GPU_KERNEL
#include "A650Abi.h"
#include "DebugUtil/DebugUtil.h"

namespace dagu_gpu {

static OpenRecord gOpenTable[kMaxOpenRecords]{};
UINT32 gOpenAttempts = 0;

OpenRecord *OpenRecordFor(int pid, bool create)
{
    if (pid <= 0) return nullptr;
    for (UINT32 i = 0; i < kMaxOpenRecords; i++) if (gOpenTable[i].pid == pid) return &gOpenTable[i];
    if (!create) return nullptr;
    for (UINT32 i = 0; i < kMaxOpenRecords; i++) if (!gOpenTable[i].pid) {
        gOpenTable[i].pid = pid;
        return &gOpenTable[i];
    }
    return nullptr;
}

const CHAR8 *MethodName(UINT32 method)
{
    switch (method) {
    case abi::kMethodQuery: return "Query";
    case abi::kMethodBoAlloc: return "BoAlloc";
    case abi::kMethodBoMap: return "BoMap";
    case abi::kMethodBoFree: return "BoFree";
    case abi::kMethodSubmit: return "Submit";
    case abi::kMethodWaitFence: return "WaitFence";
    case abi::kMethodGetTimestamp: return "GetTimestamp";
    case abi::kMethodGetStatus: return "GetStatus";
    case abi::kMethodSetMetadata: return "SetMetadata";
    case abi::kMethodGetMetadata: return "GetMetadata";
    case abi::kMethodCreateQueue: return "CreateQueue";
    case abi::kMethodCloseQueue: return "CloseQueue";
    case abi::kMethodBoCpuMap: return "BoCpuMap";
    case abi::kMethodBoCpuUnmap: return "BoCpuUnmap";
    case abi::kMethodGetDeviceInfo: return "GetDeviceInfo";
    case abi::kMethodBoImport: return "BoImport";
    case abi::kMethodSetPriority: return "SetPriority";
    case abi::kMethodNote: return "Note";
    case abi::kMethodSubmitManifest: return "SubmitManifest";
    case abi::kMethodGetSurfaceGen: return "GetSurfaceGen";
    default: return "Unknown";
    }
}

const CHAR8 *ReturnName(IOReturn r)
{
    switch ((UINT32)r) {
    case (UINT32)kIOReturnSuccess:      return "Success";
    case (UINT32)kIOReturnBadArgument:  return "BadArgument";
    case (UINT32)kIOReturnUnsupported:  return "Unsupported";
    case (UINT32)kIOReturnNotOpen:      return "NotOpen";
    case (UINT32)kIOReturnNotPermitted: return "NotPermitted";
    case (UINT32)kIOReturnNoMemory:     return "NoMemory";
    case (UINT32)kIOReturnNoSpace:      return "NoSpace";
    case (UINT32)kIOReturnNotReady:     return "NotReady";
    case (UINT32)kIOReturnTimeout:      return "Timeout";
    default:                            return "Other";
    }
}

/* 位图 → 可读方法名列表（位 n 对应方法号 n，见 A650Abi.h:34-53）。 */
const CHAR8 *BuildMethodSet(UINT32 bits, CHAR8 *out, UINT32 cap)
{
    if (!out || !cap) return "";
    out[0] = 0;
    UINT32 at = 0;
    for (UINT32 m = 0; m < 32 && at + 1 < cap; m++) {
        if (!(bits & (1u << m))) continue;
        const CHAR8 *name = MethodName(m);
        for (UINT32 i = 0; name[i] && at + 1 < cap; i++) out[at++] = name[i];
        if (at + 1 < cap) out[at++] = ',';
        out[at] = 0;
    }
    if (at && out[at - 1] == ',') out[at - 1] = 0;
    return out;
}

} // namespace dagu_gpu
#endif
