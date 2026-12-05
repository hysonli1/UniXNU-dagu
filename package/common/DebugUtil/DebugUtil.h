/* DebugUtil.h — 公共日志：LOG_INFO(TAG_GPU, "x=%u\n", v); */
#ifndef DEBUGUTIL_H
#define DEBUGUTIL_H

#include "types.h"

#if defined(__GNUC__) || defined(__clang__)
extern "C" VOID kprintf(const CHAR8 *fmt, ...)
    __attribute__((format(printf, 1, 2)));
#define DEBUGUTIL_UNLIKELY(x) __builtin_expect(!!(x), 0)
#else
extern "C" VOID kprintf(const CHAR8 *fmt, ...);
#define DEBUGUTIL_UNLIKELY(x) (x)
#endif

#define DEBUGUTIL_STR_(x)           #x
#define DEBUGUTIL_STR(x)            DEBUGUTIL_STR_(x)

#define DEBUG_TAG_STR_TAG_CORE      "CORE"
#define DEBUG_TAG_STR_TAG_UFS       "UFS"
#define DEBUG_TAG_STR_TAG_GPU       "GPU"
#define DEBUG_TAG_STR_TAG_CPU       "CPU"
#define DEBUG_TAG_STR_TAG_DISPLAY   "DISPLAY"
#define DEBUG_TAG_STR_TAG_BLUETOOTH "Bluetooth"
#define DEBUG_TAG_STR_TAG_WIFI      "WIFI"
#define DEBUG_TAG_STR_TAG_TOUCH     "Touch"
#define DEBUG_TAG_STR_TAG_AUDIO     "Audio"
#define DEBUG_TAG_STR_TAG_TOOL      "Tool"
#define DEBUG_TAG_STR_TAG_DEBUG     "DEBUG"
#define DEBUG_TAG_STR_(tag)         DEBUG_TAG_STR_##tag
#define DEBUG_TAG_STR(tag)          DEBUG_TAG_STR_(tag)

#define DEBUG_TAG_LIST(X)                                                       \
    X(TAG_CORE,      DEBUG_TAG_STR_TAG_CORE)                                    \
    X(TAG_UFS,       DEBUG_TAG_STR_TAG_UFS)                                     \
    X(TAG_GPU,       DEBUG_TAG_STR_TAG_GPU)                                     \
    X(TAG_CPU,       DEBUG_TAG_STR_TAG_CPU)                                     \
    X(TAG_DISPLAY,   DEBUG_TAG_STR_TAG_DISPLAY)                                 \
    X(TAG_BLUETOOTH, DEBUG_TAG_STR_TAG_BLUETOOTH)                               \
    X(TAG_WIFI,      DEBUG_TAG_STR_TAG_WIFI)                                    \
    X(TAG_TOUCH,     DEBUG_TAG_STR_TAG_TOUCH)                                   \
    X(TAG_AUDIO,     DEBUG_TAG_STR_TAG_AUDIO)                                   \
    X(TAG_TOOL,      DEBUG_TAG_STR_TAG_TOOL)                                    \
    X(TAG_DEBUG,     DEBUG_TAG_STR_TAG_DEBUG)

enum Tag : UINT32 {
#define DEBUG_TAG_AS_ENUM(id, name) id,
    DEBUG_TAG_LIST(DEBUG_TAG_AS_ENUM)
#undef DEBUG_TAG_AS_ENUM
    TAG_MAX
};

enum Mask : UINT32 {
    MASK_V      = 1u << 0,
    MASK_D      = 1u << 1,
    MASK_I      = 1u << 2,
    MASK_W      = 1u << 3,
    MASK_E      = 1u << 4,
    MASK_ALL    = MASK_V | MASK_D | MASK_I | MASK_W | MASK_E,
    MASK_NONE   = 0,
    MASK_DEFAULT = MASK_I | MASK_W | MASK_E
};

/* 可选编译期裁剪掩码：默认 MASK_ALL（保留运行期 boot-arg 动态开启所有级别）；
 * 若构建时传 -DDEBUGUTIL_COMPILE_MASK=0x1c（I|W|E），则 DEBUG/VERBOSE 在编译期直接死代码消除。 */
#ifndef DEBUGUTIL_COMPILE_MASK
#define DEBUGUTIL_COMPILE_MASK MASK_ALL
#endif

class DebugUtil {
public:
    /* level[] 始终保存「已生效的掩码」（enabled==0 时全清 0），单 cache line 对齐，
     * 使热路径 ShouldLog() 只需一次数组 load + 一次位测试。 */
    static UINT32                   enabled;
    alignas(64) static UINT32       level[TAG_MAX];
    static volatile UINT64          spins;

    /* 热路径内联门控：编译期常量 tag 下越界判断自动折叠，仅剩单次 relaxed load + 位测试。 */
    static inline bool ShouldLog(Tag tag, UINT32 bit)
    {
        if ((static_cast<UINT32>(DEBUGUTIL_COMPILE_MASK) & bit) == 0u) {
            return false;
        }
        if (static_cast<UINT32>(tag) >= static_cast<UINT32>(TAG_MAX)) {
            return false;
        }
        return (__atomic_load_n(&level[tag], __ATOMIC_RELAXED) & bit) != 0u;
    }

    static inline bool IsEnabled()
    {
        return __atomic_load_n(&enabled, __ATOMIC_RELAXED) != 0u;
    }

    static VOID   Enable(bool on);
    static VOID   SetLevel(Tag tag, UINT32 mask);
    static VOID   SetAll(UINT32 mask);
    /* 从内核启动参数统一初始化日志开关与掩码（幂等，只在首次调用时解析一次）：
     *   dagu-log-enable=<0|1>    全局总开关（默认 1）
     *   dagu-log-mask=<mask>     所有 tag 统一掩码（bit0=V,1=D,2=I,3=W,4=E；默认 0x1c=I|W|E）
     *   dagu-log-<tag>=<mask>    按模块覆写（core/ufs/gpu/cpu/display/bt/wifi/touch/audio/tool/debug） */
    static VOID   InitFromBootArgs();

    static VOID   spin(bool enable, const CHAR8 *str);
    /* 无条件 panic（测试/取证用）：裸 panic，不做预 flush，用来验证 XNU panic 钩子本身。
     * 默认路径不调用；只在受 boot arg 控制的测试分支里用。 */
    static VOID   panic_now(const CHAR8 *str);

private:
    /* 保留配置掩码，Enable(false) 清零 level[] 后，Enable(true) 可完整恢复。 */
    static UINT32                   saved_level_[TAG_MAX];
};

#if defined(__FILE_NAME__)
/* Clang 原生提供不含目录的文件名字面量：整个前缀在编译期拼接进格式串，
 * kprintf 运行期前缀参数从 7 个减为 1 个（__func__），无运行期路径扫描，也不泄露宿主绝对路径。 */
#define LOG_AT_(TAG, LVL_STR, BIT, FMT, ...)                                    \
    do {                                                                        \
        if (DEBUGUTIL_UNLIKELY(::DebugUtil::ShouldLog((TAG), (BIT)))) {         \
            kprintf("[" LVL_STR " " DEBUG_TAG_STR(TAG) "] "                     \
                    __FILE_NAME__ ":" DEBUGUTIL_STR(__LINE__) " %s() " FMT,     \
                    __func__, ##__VA_ARGS__);                                   \
        }                                                                       \
    } while (0)

#define LOG_S_AT_(TAG, LVL_STR, BIT, SEC, FMT, ...)                             \
    do {                                                                        \
        if (DEBUGUTIL_UNLIKELY(::DebugUtil::ShouldLog((TAG), (BIT)))) {         \
            kprintf("[" LVL_STR " " DEBUG_TAG_STR(TAG) "::" SEC "] "            \
                    __FILE_NAME__ ":" DEBUGUTIL_STR(__LINE__) " %s() " FMT,     \
                    __func__, ##__VA_ARGS__);                                   \
        }                                                                       \
    } while (0)
#else
/* 回退分支（无 __FILE_NAME__ 的编译器）：constexpr 编译期提取 basename。 */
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

#define LOG_AT_(TAG, LVL_STR, BIT, FMT, ...)                                    \
    do {                                                                        \
        if (DEBUGUTIL_UNLIKELY(::DebugUtil::ShouldLog((TAG), (BIT)))) {         \
            constexpr const CHAR8 *dagu_log_file_ =                             \
                dagu_debug_file_base(__FILE__);                                 \
            kprintf("[" LVL_STR " " DEBUG_TAG_STR(TAG) "] %s:"                  \
                    DEBUGUTIL_STR(__LINE__) " %s() " FMT,                       \
                    dagu_log_file_, __func__, ##__VA_ARGS__);                   \
        }                                                                       \
    } while (0)

#define LOG_S_AT_(TAG, LVL_STR, BIT, SEC, FMT, ...)                             \
    do {                                                                        \
        if (DEBUGUTIL_UNLIKELY(::DebugUtil::ShouldLog((TAG), (BIT)))) {         \
            constexpr const CHAR8 *dagu_log_file_ =                             \
                dagu_debug_file_base(__FILE__);                                 \
            kprintf("[" LVL_STR " " DEBUG_TAG_STR(TAG) "::" SEC "] %s:"         \
                    DEBUGUTIL_STR(__LINE__) " %s() " FMT,                       \
                    dagu_log_file_, __func__, ##__VA_ARGS__);                   \
        }                                                                       \
    } while (0)
#endif

#define LOG_VERBOSE(TAG, FMT, ...)          LOG_AT_(TAG, "V", MASK_V, FMT, ##__VA_ARGS__)
#define LOG_DEBUG(TAG, FMT, ...)            LOG_AT_(TAG, "D", MASK_D, FMT, ##__VA_ARGS__)
#define LOG_INFO(TAG, FMT, ...)             LOG_AT_(TAG, "I", MASK_I, FMT, ##__VA_ARGS__)
#define LOG_WARN(TAG, FMT, ...)             LOG_AT_(TAG, "W", MASK_W, FMT, ##__VA_ARGS__)
#define LOG_ERROR(TAG, FMT, ...)            LOG_AT_(TAG, "E", MASK_E, FMT, ##__VA_ARGS__)

#define LOG_S_VERBOSE(TAG, SEC, FMT, ...)   LOG_S_AT_(TAG, "V", MASK_V, SEC, FMT, ##__VA_ARGS__)
#define LOG_S_DEBUG(TAG, SEC, FMT, ...)     LOG_S_AT_(TAG, "D", MASK_D, SEC, FMT, ##__VA_ARGS__)
#define LOG_S_INFO(TAG, SEC, FMT, ...)      LOG_S_AT_(TAG, "I", MASK_I, SEC, FMT, ##__VA_ARGS__)
#define LOG_S_WARN(TAG, SEC, FMT, ...)      LOG_S_AT_(TAG, "W", MASK_W, SEC, FMT, ##__VA_ARGS__)
#define LOG_S_ERROR(TAG, SEC, FMT, ...)     LOG_S_AT_(TAG, "E", MASK_E, SEC, FMT, ##__VA_ARGS__)

#endif
