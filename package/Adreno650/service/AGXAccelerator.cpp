/* SPDX-License-Identifier: MIT */
/*
 * AGXAccelerator —— 真正继承 `IOAcceleratorES` 的加速器服务（Metal 发现目标）。
 *
 * 存在的理由：Metal 的发现流程是
 *     IOServiceMatching("IOAcceleratorES") -> 读 MetalPluginName -> 加载对应 bundle
 * 我们早先发布的是一个普通 `IOService`（`A650AcceleratorService`），还试过
 * `IOClass="IOAcceleratorES"` 别名与 `mc->alloc()` 直接实例化，两者在真机上都失败了：
 *   - 别名：Metal 不认（属性读取只有 IOKit 内部的 IOBusyInterest / IORematchPersonality）；
 *   - alloc：`IOAcceleratorES` 是 `OSDeclareAbstractStructors` 抽象类，alloc() 返回空。
 * 所以必须是真子类。
 *
 * 而父类只在运行期加载的 `com.apple.iokit.IOGPUFamily` kext 里，本内核又是静态链接，
 * 因此：
 *   ① 基类在 IOAcceleratorESBase.h 里本地声明（布局与审计 ABI 一致，sizeof==136）；
 *   ② 三个符号（构造别名/析构/元类）由构建脚本用 `.set` 钉到审计地址；
 *   ③ **本 TU 的静态初始化器被 objcopy 从 `__DATA,__mod_init_func` 移出**，
 *      改由 `A650Accelerator.cpp` 在 IOGPUFamily 加载之后手工调用
 *      （`dagu_accelerator_static_init()`），否则父元类还不存在，注册会失败。
 */
#ifdef DAGU_GPU_KERNEL

#include "IOAcceleratorESBase.h"

/* DebugUtil v2：日志统一走模块/子模块枚举，本 TU 用 TAG_GPU + GPU_PROBE。
 * 放在 IOKit 头之后，与 A650Publish.cpp / A650UserClient.cpp 的包含顺序一致
 * （内核 IOKit 头不 typedef BOOL，types.h 的 BOOL 不冲突，无需 SYS_NO_BOOL）。 */
#include "DebugUtil/DebugUtil.h"

#include <IOKit/IOLib.h>
#include <IOKit/IOUserClient.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSMetaClass.h>
#include <mach/kmod.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSString.h>

/* 内核自身的 kmod 句柄：OSMetaClass::preModLoad 需要它来给"本模块"分配元类表。
 * 定义在 libkern/c++/OSKext.cpp:387，OSRuntime.cpp:114 也是同样地 extern 引用它。 */
extern "C" { extern kmod_info_t g_kernel_kmod_info; }

/* 由 A650Accelerator.cpp 注册：把它现有的 user client 创建逻辑借给本类使用，
 * 这样加速器的 open 能走到我们自己的 AGXDeviceUserClient（16 方法 ABI）。
 * 用函数指针而不是直接调用，避免两个 TU 互相依赖、谁先编都行。 */
typedef IOReturn (*DaguNewUserClientFn)(IOService *provider, task_t owningTask,
                                        void *securityID, UInt32 type,
                                        OSDictionary *properties,
                                        IOUserClient **handler);

static DaguNewUserClientFn gNewUserClient = nullptr;

extern "C" void dagu_accelerator_set_new_user_client(DaguNewUserClientFn fn)
{
	gNewUserClient = fn;
}

class AGXAccelerator : public IOAcceleratorES {
	OSDeclareDefaultStructors(AGXAccelerator)
public:
	bool start(IOService *provider) override;
	IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
	    OSDictionary *properties, IOUserClient **handler) override;
	OSObject *copyProperty(const OSSymbol *key) const override;
	OSObject *copyProperty(const OSString *key) const override;
	OSObject *copyProperty(const char *key) const override;
};

OSDefineMetaClassAndStructors(AGXAccelerator, IOAcceleratorES)

/*
 * 由 IOKit 按 personality 实例化时调用（见 A650Accelerator.cpp 的 addAcceleratorPersonality）。
 * 属性必须在这里设置：这样 Metal 读 MetalPluginName 时看到的就是这个"被驱动"的实例。
 */
bool AGXAccelerator::start(IOService *provider)
{
	/* 基类 IOAcceleratorES 没有覆盖 start（只有析构与 getMetaClass），
	 * 因此直接调 IOService::start —— 也就不会引入基类 vtable 的引用。 */
	if (!IOService::start(provider)) {
		return false;
	}
	setName("AGXAccelerator");
	setProperty("MetalPluginName", "NativeAdrenoMetal");
	setProperty("MetalPluginClassName", "NativeAdrenoMetalDevice");
	setProperty("NativeSandboxGrantProcess",
	    "backboardd,SpringBoard,MobileSafari,com.apple.WebKit,InputUI,MobileSlideShow,"
	    "Preferences,iconservicesagen,PosterBoard,PridePosterExten,CollectionsPoste,"
	    "AegirPoster,KaleidoscopePost,PhotosPosterProv,UnityPosterExten,GradientPosterEx,"
	    "EmojiPosterExten,WidgetRenderer_D,MTLCompilerServi,chronod,"
	    "PhotosUIService,Spotlight,MobileNotes,MobileTimer,MobileCal,Weather,Files,Maps,"
	    "Books,Music,Tips,Reminders,Contacts,Shortcuts");
	setProperty("AGXAccelerator", kOSBooleanTrue);
	LOG_INFO(TAG_GPU, GPU_PROBE, "AGXAccelerator::start(provider=%s)\n",
	    provider && provider->getName() ? provider->getName() : "-");
	return true;
}

IOReturn AGXAccelerator::newUserClient(task_t owningTask, void *securityID, UInt32 type,
    OSDictionary *properties, IOUserClient **handler)
{
	if (!gNewUserClient) {
		/* 内核侧还没接上（或本类先于 A650Accelerator 发布），干净拒绝。 */
		return kIOReturnUnsupported;
	}
	return gNewUserClient(this, owningTask, securityID, type, properties, handler);
}

OSObject *AGXAccelerator::copyProperty(const OSSymbol *key) const
{
	return IORegistryEntry::copyProperty(key);
}

OSObject *AGXAccelerator::copyProperty(const OSString *key) const
{
	return IORegistryEntry::copyProperty(key);
}

OSObject *AGXAccelerator::copyProperty(const char *key) const
{
	return IORegistryEntry::copyProperty(key);
}

/* ------------------------------------------------------------------ */
/* staging 入口：构建脚本把本 TU 的静态初始化器改名并从 __DATA,__mod_init_func 移出
 * （见 scripts/dagu/dagu-gpu-accelerator.py），这里显式声明它以便手工调用。 */
void dagu_accelerator_static_init(void) __asm__("__GLOBAL__sub_I_AGXAccelerator.cpp");

extern "C" IOService *dagu_accelerator_allocate(void)
{
	return new AGXAccelerator;
}

extern "C" unsigned dagu_accelerator_instance_size(void);

/*
 * 一个函数做完 staging + 创建，调用方（A650Accelerator.cpp）不需要理解 preModLoad 细节：
 *   1) preModLoad 给本模块开一个元类表窗口；
 *   2) 手工执行本 TU 的静态初始化器 —— 此刻父元类 IOAcceleratorES 已存在
 *      （调用方必须先成功加载 com.apple.iokit.IOGPUFamily 并校验 classSize==136）；
 *   3) postModLoad 收尾，元类正式可实例化；
 *   4) 实例化并返回。
 * 任何一步失败都返回 nullptr，调用方保留旧的普通 IOService 服务作回落。
 */
extern "C" IOService *dagu_accelerator_create(void)
{
	void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
	if (!handle) {
		LOG_ERROR(TAG_GPU, GPU_PROBE, "accelerator staging: preModLoad failed\n");
		return nullptr;
	}
	dagu_accelerator_static_init();
	const IOReturn loaded = OSMetaClass::postModLoad(handle);
	if (loaded != kIOReturnSuccess) {
		LOG_DEBUG(TAG_GPU, GPU_PROBE, "accelerator staging: postModLoad=0x%x\n", (unsigned)loaded);
		return nullptr;
	}
	const unsigned size = dagu_accelerator_instance_size();
	if (size != 136) {
		LOG_DEBUG(TAG_GPU, GPU_PROBE, "accelerator staging: instance size=%u (expect 136)\n", size);
		return nullptr;
	}
	IOService *acc = dagu_accelerator_allocate();
	if (!acc) {
		LOG_ERROR(TAG_GPU, GPU_PROBE, "accelerator staging: allocate failed\n");
	}
	return acc;
}

extern "C" unsigned dagu_accelerator_instance_size(void)
{
	return (unsigned)sizeof(AGXAccelerator);
}

#endif /* DAGU_GPU_KERNEL */
