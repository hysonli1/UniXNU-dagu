/*
 * DebugUtil.h — 公共日志框架 v2
 *
 * 用法示例：
 *   // 1. 模块初始化（默认全 0 静默，由各模块自设默认掩码 + 读取 boot-arg 覆盖）：
 *   DebugUtil::SetMasks(TAG_GPU, MASK_I | MASK_W | MASK_E, MASK_SUB_ALL);
 *   DebugUtil::ApplyBootArgs(TAG_GPU, MASK_ALL);   // 检测 dagu-log-gpu-{v,d,i,w,e}
 *
 *   // 2. 日常打印（强类型绑定模块与子模块，热路径仅 2 条 ARM64 指令 ldr + tbnz）：
 *   LOG_INFO(TAG_GPU, GPU_SMMU, "map iova=0x%llx\n", iova);
 *   LOG_DEBUG(TAG_DISPLAY, DISP_SWAP, "swap seq=%u\n", seq);
 *
 *   // 3. 必打日志（不受 mask / enable 控制，始终输出）：
 *   LOG_ALWAYS(TAG_CORE, CORE_INIT, "enter desktop\n");
 */
#ifndef DEBUGUTIL_H
#define DEBUGUTIL_H

#include "types.h"

#if defined(__GNUC__) || defined(__clang__)
#  define DEBUGUTIL_UNLIKELY(x)     __builtin_expect(!!(x), 0)
#  define DEBUGUTIL_PRINTFLIKE(f,a) __attribute__((format(printf, f, a)))
#else
#  define DEBUGUTIL_UNLIKELY(x)     (x)
#  define DEBUGUTIL_PRINTFLIKE(f,a)
#endif

#define DEBUGUTIL_STR_(x)           #x
#define DEBUGUTIL_STR(x)            DEBUGUTIL_STR_(x)

/* 把子模块位号转成 64-bit 单比特掩码，便于模块按位或组合子模块默认值 */
#define DEBUGUTIL_SUB_BIT(sub)      (1ULL << static_cast<UINT32>(sub))

/* ============================================================================
 * 1. 模块枚举与子模块枚举（由 DebugTags.def 统一展开）
 * ============================================================================ */

enum ModuleTag : UINT32 {
#define MODULE_TAG(id, name, arg)   id,
#define MODULE_SUB(sub, name, bit)
#define MODULE_TAG_END()
#include "DebugTags.def"
#undef MODULE_TAG
#undef MODULE_SUB
#undef MODULE_TAG_END
    MODULE_MAX
};

/* 每个模块拥有独立的子模块枚举类型，保证 LOG_*(TAG_GPU, DISP_GOP, ...) 在编译期报错 */
template <ModuleTag Mod>
struct ModuleSubTrait;

#define MODULE_TAG(id, name, arg)                                               \
    enum SubOf_##id : UINT32 {
#define MODULE_SUB(sub, name, bit)                                              \
        sub = (bit),
#define MODULE_TAG_END()                                                        \
    };
#include "DebugTags.def"
#undef MODULE_TAG
#undef MODULE_SUB
#undef MODULE_TAG_END

#define MODULE_TAG(id, name, arg)                                               \
    template <> struct ModuleSubTrait<id> { typedef SubOf_##id Type; };
#define MODULE_SUB(sub, name, bit)
#define MODULE_TAG_END()
#include "DebugTags.def"
#undef MODULE_TAG
#undef MODULE_SUB
#undef MODULE_TAG_END

/* ============================================================================
 * 2. 日志级别：行下标 (LevelIdx) vs 多级位掩码 (LevelMask)
 *
 * - LevelIdx  是数组行号（0..4），一次定位一个级别，用于 eff[mod][lvl] 和 SetMask。
 * - LevelMask 是位掩码（1<<0..1<<4），用于按位或组合多个级别，传给 SetMasks / ApplyBootArgs。
 * - LOG_ALWAYS 不受掩码控制，不进入 LevelIdx / eff 表。
 * ============================================================================ */

enum LevelIdx : UINT32 {
    LVL_V     = 0,
    LVL_D     = 1,
    LVL_I     = 2,
    LVL_W     = 3,
    LVL_E     = 4,
    LVL_COUNT = 5
};

enum LevelMask : UINT32 {
    MASK_NONE = 0u,
    MASK_V    = (1u << LVL_V),
    MASK_D    = (1u << LVL_D),
    MASK_I    = (1u << LVL_I),
    MASK_W    = (1u << LVL_W),
    MASK_E    = (1u << LVL_E),
    MASK_ALL  = MASK_V | MASK_D | MASK_I | MASK_W | MASK_E
};

static constexpr UINT64 MASK_SUB_NONE = 0ULL;
static constexpr UINT64 MASK_SUB_ALL  = ~0ULL;

/* ============================================================================
 * 3. 编译期裁剪开关（Release 下彻底消除 VERBOSE / DEBUG 及其格式串）
 * ============================================================================ */

#if defined(DEBUGUTIL_RELEASE) ||                                               \
    (!defined(DEBUG) && !defined(DEVELOPMENT) && !defined(DEBUGUTIL_HOSTED))
#  ifndef DAGU_COMPILE_LOG_V
#    define DAGU_COMPILE_LOG_V 0
#  endif
#  ifndef DAGU_COMPILE_LOG_D
#    define DAGU_COMPILE_LOG_D 0
#  endif
#else
#  ifndef DAGU_COMPILE_LOG_V
#    define DAGU_COMPILE_LOG_V 1
#  endif
#  ifndef DAGU_COMPILE_LOG_D
#    define DAGU_COMPILE_LOG_D 1
#  endif
#endif

/* ============================================================================
 * 4. DebugUtil 主类
 * ============================================================================ */

class DebugUtil {
public:
    struct SubMeta {
        const CHAR8 *name;
        UINT8        bit;
    };

    struct ModuleMeta {
        const CHAR8   *name;      /* 日志打印名，如 "GPU" / "Bluetooth" */
        const CHAR8   *argName;   /* boot-arg 与串口短名，如 "gpu" / "bt" */
        const SubMeta *subs;
        UINT32         subCount;
    };

    /* 串口/控制台输出回调（解耦 USB 等具体传输层） */
    typedef VOID (*OutFn)(VOID *ctx, const CHAR8 *str);

    /* 全局总开关（1=按各模块掩码输出；0=清空 eff 静默全部受控日志，不影响 LOG_ALWAYS） */
    static UINT32 enabled;

    /* 热路径唯一读取的二维生效掩码表：
     *   - 默认全 0（全静默），由各模块自行 SetMask/SetMasks 或 ApplyBootArgs 开启；
     *   - eff[mod][lvl] 的 bit k == 1 表示该模块的第 k 号子模块在 lvl 级别允许打印。 */
    alignas(64) static UINT64 eff[MODULE_MAX][LVL_COUNT];

    static volatile UINT64 spins;

    /* 热路径门控（强类型模板版）：编译期校验 sub 属于 Mod，-O2 下折叠为 2 条指令 (ldr + tbnz) */
    template <ModuleTag Mod>
    static inline bool ShouldLog(LevelIdx lvl, typename ModuleSubTrait<Mod>::Type sub)
    {
        const UINT32 bit = static_cast<UINT32>(sub);
        if (static_cast<UINT32>(Mod) >= static_cast<UINT32>(MODULE_MAX) ||
            static_cast<UINT32>(lvl) >= static_cast<UINT32>(LVL_COUNT) ||
            bit >= 64u) {
            return false;
        }
        return ((__atomic_load_n(&eff[Mod][lvl], __ATOMIC_RELAXED) >> bit) & 1ULL) != 0ULL;
    }

    /* 热路径门控（动态参数版，供需要外部过滤 IOLog 等场景调用） */
    static inline bool ShouldLog(ModuleTag mod, LevelIdx lvl, UINT32 subBit)
    {
        if (static_cast<UINT32>(mod) >= static_cast<UINT32>(MODULE_MAX) ||
            static_cast<UINT32>(lvl) >= static_cast<UINT32>(LVL_COUNT) ||
            subBit >= 64u) {
            return false;
        }
        return ((__atomic_load_n(&eff[mod][lvl], __ATOMIC_RELAXED) >> subBit) & 1ULL) != 0ULL;
    }

    static inline bool IsEnabled()
    {
        return __atomic_load_n(&enabled, __ATOMIC_RELAXED) != 0u;
    }

    /* DebugUtil 全局初始化（幂等）：仅检测 dagu-video-console=<0|1> 屏幕日志开关 */
    static VOID Init();

    /* 全局总开关：关闭时清零 eff，打开时从 saved_ 完整恢复 */
    static VOID Enable(bool on);

    /* 单级别 / 多级别设置某模块的 64-bit 子模块掩码 */
    static VOID   SetMask(ModuleTag mod, LevelIdx lvl, UINT64 subMask);
    static VOID   SetMasks(ModuleTag mod, UINT32 levelMask, UINT64 subMask);
    static UINT64 GetMask(ModuleTag mod, LevelIdx lvl);

    /* 模块初始化时调用：按 levelMask (bit0..4 = v/d/i/w/e) 拼接
     * "dagu-log-<argName>-<v|d|i|w|e>" 查询 boot-arg，存在则覆写对应级别掩码 */
    static VOID ApplyBootArgs(ModuleTag mod, UINT32 levelMask = MASK_ALL);

    /* 屏幕控制台日志开关（联动内核 dagu_video_console_active） */
    static VOID SetVideoConsole(bool on);
    static bool IsVideoConsoleActive();

    /* 元数据查询（慢路径格式化 & DebugConsole 共用） */
    static const CHAR8      *ModuleName(ModuleTag mod);
    static const CHAR8      *SubName(ModuleTag mod, UINT32 subBit);
    static const ModuleMeta *GetModuleMeta(ModuleTag mod);

    /* 统一日志输出入口：
     *   - 屏幕控制台开启时走 kprintf（屏幕 + msgbuf）
     *   - 屏幕控制台关闭时走 bsd_log_lock(oslog_is_safe()) + vprintf_log_locked（纯 msgbuf，不关中断） */
    static VOID LogPrint(const CHAR8 *fmt, ...) DEBUGUTIL_PRINTFLIKE(1, 2);

    /* 控制台命令入口（实现在 DebugConsole.cpp）：
     *   处理 log.level / log.status / log.list / log.enable / log.screen / log.help；
     *   若 line 属于 log.* 命令则处理并返回 true，否则返回 false。 */
    static bool HandleCommand(const CHAR8 *line, OutFn out, VOID *ctx);

    static VOID spin(bool enable, const CHAR8 *str);

    /* 无条件 panic（测试/取证用）：裸 panic，不做预 flush，用于验证 XNU panic 钩子本身 */
    static VOID panic_now(const CHAR8 *str);

private:
    /* 保留配置掩码：Enable(false) 清零 eff 后，Enable(true) 可完整恢复 */
    static UINT64           saved_[MODULE_MAX][LVL_COUNT];
    static const ModuleMeta kModuleTable[MODULE_MAX];
};

/* ============================================================================
 * 5. 统一日志宏（强制携带模块与子模块；无旧版 LOG_S_*）
 * ============================================================================ */

#if defined(__FILE_NAME__)
#  define LOG_AT_(MOD, LVL_IDX, LVL_STR, SUB, FMT, ...)                         \
    do {                                                                        \
        if (DEBUGUTIL_UNLIKELY(::DebugUtil::ShouldLog<(MOD)>((LVL_IDX), (SUB)))) { \
            ::DebugUtil::LogPrint(                                              \
                "[" LVL_STR " %s::%s] "                                         \
                __FILE_NAME__ ":" DEBUGUTIL_STR(__LINE__) " %s() " FMT,         \
                ::DebugUtil::ModuleName(MOD),                                   \
                ::DebugUtil::SubName((MOD), static_cast<UINT32>(SUB)),          \
                __func__, ##__VA_ARGS__);                                       \
        }                                                                       \
    } while (0)

#  define LOG_ALWAYS(MOD, SUB, FMT, ...)                                        \
    do {                                                                        \
        const ::ModuleSubTrait<(MOD)>::Type dagu_sub_ = (SUB);                  \
        ::DebugUtil::LogPrint(                                                  \
            "[A %s::%s] "                                                       \
            __FILE_NAME__ ":" DEBUGUTIL_STR(__LINE__) " %s() " FMT,             \
            ::DebugUtil::ModuleName(MOD),                                       \
            ::DebugUtil::SubName((MOD), static_cast<UINT32>(dagu_sub_)),        \
            __func__, ##__VA_ARGS__);                                           \
    } while (0)
#else
static constexpr const CHAR8 *dagu_debug_file_base(const CHAR8 *path)
{
    const CHAR8 *base = path;
    while (*path != '\0') {
        if (*path == '/' || *path == '\\') {
            base = path + 1;
        }
        path++;
    }
    return base;
}

#  define LOG_AT_(MOD, LVL_IDX, LVL_STR, SUB, FMT, ...)                         \
    do {                                                                        \
        if (DEBUGUTIL_UNLIKELY(::DebugUtil::ShouldLog<(MOD)>((LVL_IDX), (SUB)))) { \
            constexpr const CHAR8 *dagu_log_file_ =                             \
                dagu_debug_file_base(__FILE__);                                 \
            ::DebugUtil::LogPrint(                                              \
                "[" LVL_STR " %s::%s] %s:" DEBUGUTIL_STR(__LINE__) " %s() " FMT,\
                ::DebugUtil::ModuleName(MOD),                                   \
                ::DebugUtil::SubName((MOD), static_cast<UINT32>(SUB)),          \
                dagu_log_file_, __func__, ##__VA_ARGS__);                       \
        }                                                                       \
    } while (0)

#  define LOG_ALWAYS(MOD, SUB, FMT, ...)                                        \
    do {                                                                        \
        const ::ModuleSubTrait<(MOD)>::Type dagu_sub_ = (SUB);                  \
        constexpr const CHAR8 *dagu_log_file_ =                                 \
            dagu_debug_file_base(__FILE__);                                     \
        ::DebugUtil::LogPrint(                                                  \
            "[A %s::%s] %s:" DEBUGUTIL_STR(__LINE__) " %s() " FMT,              \
            ::DebugUtil::ModuleName(MOD),                                       \
            ::DebugUtil::SubName((MOD), static_cast<UINT32>(dagu_sub_)),        \
            dagu_log_file_, __func__, ##__VA_ARGS__);                           \
    } while (0)
#endif

#if DAGU_COMPILE_LOG_V
#  define LOG_VERBOSE(MOD, SUB, FMT, ...) LOG_AT_(MOD, LVL_V, "V", SUB, FMT, ##__VA_ARGS__)
#else
#  define LOG_VERBOSE(MOD, SUB, FMT, ...) do { } while (0)
#endif

#if DAGU_COMPILE_LOG_D
#  define LOG_DEBUG(MOD, SUB, FMT, ...)   LOG_AT_(MOD, LVL_D, "D", SUB, FMT, ##__VA_ARGS__)
#else
#  define LOG_DEBUG(MOD, SUB, FMT, ...)   do { } while (0)
#endif

#define LOG_INFO(MOD, SUB, FMT, ...)      LOG_AT_(MOD, LVL_I, "I", SUB, FMT, ##__VA_ARGS__)
#define LOG_WARN(MOD, SUB, FMT, ...)      LOG_AT_(MOD, LVL_W, "W", SUB, FMT, ##__VA_ARGS__)
#define LOG_ERROR(MOD, SUB, FMT, ...)     LOG_AT_(MOD, LVL_E, "E", SUB, FMT, ##__VA_ARGS__)

#endif /* DEBUGUTIL_H */
