/* SPDX-License-Identifier: MIT */
/*
 * IOAcceleratorES 基类声明（vendored）。
 *
 * Adapted from UniXNU/drivers/AdrenoMetal/OriginalAcceleratorABI.h（MIT）与
 * UniXNU/scripts/data/ioaccelerator-base-abi.json（审计过的 ABI 地址表）。
 * 只保留声明与断言：原实现不做任何操作级覆盖，也没有额外的字段。
 *
 * 为什么需要自己声明：真正的 `IOAcceleratorES` 类只在运行期加载的
 * `com.apple.iokit.IOGPUFamily` kext 里存在（本板 `kernel.json` 的 components 里有它），
 * 而我们的驱动是静态链接进内核的，链接期拿不到它的符号。
 * 做法（与参考实现一致）：
 *   ① 这里声明一个布局完全一致的基类（`sizeof == 136`，无额外字段、无操作覆盖）；
 *   ② 构建期用 `.set` 把三个需要解析的符号钉到已审计的绝对地址
 *      （见 scripts/dagu/dagu-gpu-accelerator.py 与 data/ioaccelerator-base-abi.json）；
 *   ③ 运行期把类的静态初始化器 staging 到 IOGPUFamily 加载之后再执行
 *      （OSMetaClass::preModLoad -> 手工调用 -> postModLoad）。
 *
 * 本板实测证据（2026-12-03 真机日志 boot-probe）：
 *   probe: IOGPUFamily load=0x0 IOAcceleratorES metaclass=0xfffffff006aeb688 classSize=136 (expect 136)
 *   —— 运行期元类地址与 data/ioaccelerator-base-abi.json 的 "metaclass" 完全一致，
 *   classSize 也与本文件的断言一致，说明该审计 ABI 就是本镜像的。
 */
#pragma once

#include <IOKit/IOService.h>

class IOAcceleratorES : public IOService {
	OSDeclareAbstractStructors(IOAcceleratorES)
};

/* 权威约束：Apple 的加速器基类与 IOService 同尺寸（136 字节），除析构与
 * getMetaClass 外没有操作级覆盖（见 ABI 审计的 "operational_overrides": []）。 */
static_assert(sizeof(IOService) == 136 && sizeof(IOAcceleratorES) == 136,
    "IOAcceleratorES base must keep the audited 136-byte IOService layout");
