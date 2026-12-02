/* DebugUtil.h — 公共日志：LOG_INFO(TAG_GPU, "x=%u\n", v); */
#ifndef DEBUGUTIL_H
#define DEBUGUTIL_H

#include "types.h"

extern "C" VOID kprintf(const CHAR8 *fmt, ...);

#define DEBUG_TAG_LIST(X)                                                       \
    X(TAG_CORE,      "CORE")                                                    \
    X(TAG_UFS,       "UFS")                                                     \
    X(TAG_GPU,       "GPU")                                                     \
    X(TAG_CPU,       "CPU")                                                     \
    X(TAG_DISPLAY,   "DISPLAY")                                                 \
    X(TAG_BLUETOOTH, "Bluetooth")                                               \
    X(TAG_WIFI,      "WIFI")                                                    \
    X(TAG_TOUCH,     "Touch")                                                   \
    X(TAG_AUDIO,     "Audio")                                                   \
    X(TAG_TOOL,      "Tool")                                                    \
    X(TAG_DEBUG,     "DEBUG")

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

class DebugUtil {
public:
    static UINT32                   enabled;
    static UINT32                   level[TAG_MAX];
    static const CHAR8 *const       name[TAG_MAX];

    static volatile UINT64      spins;

    static VOID   Enable(bool on);
    static bool   IsEnabled();
    static VOID   SetLevel(Tag tag, UINT32 mask);
    static VOID   SetAll(UINT32 mask);
    static UINT32 GetLevel(Tag tag);

    static VOID   spin(bool enable, const CHAR8 *str);
    static VOID   spin_mark(bool enable, const CHAR8 *str, INT32 input);
    /* 条件 panic：debug-point-value==input 时主动 panic（并先落一次持久日志）。 */
    static VOID   panic_mark(bool enable, const CHAR8 *str, INT32 input);
    /* 无条件 panic（测试/取证用）：裸 panic，不做预 flush，用来验证 XNU panic 钩子本身。
     * 默认路径不调用；只在受 boot arg 控制的测试分支里用。 */
    static VOID   panic_now(const CHAR8 *str);
};

/* 日志只保留文件名（不含目录）：不依赖 __FILE_NAME__，内核编译记录不保证它可用。 */
static inline const CHAR8 *dagu_debug_file_base(const CHAR8 *path)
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
#define DEBUGUTIL_FILE      dagu_debug_file_base(__FILE__)

#define LOG_AT_(TAG, LVL, BIT, SEC, FMT, ...)                                   \
    do {                                                                        \
        if (::DebugUtil::enabled && (::DebugUtil::level[(TAG)] & (BIT))) {      \
            kprintf("[%c %s%s%s] %s:%d %s() " FMT, (LVL),                      \
                    ::DebugUtil::name[(TAG)],                                   \
                    ((SEC)[0] != '\0') ? "::" : "", (SEC),                      \
                    DEBUGUTIL_FILE, __LINE__, __func__, ##__VA_ARGS__);         \
        }                                                                       \
    } while (0)

#define LOG_VERBOSE(TAG, FMT, ...)          LOG_AT_(TAG, 'V', MASK_V, "", FMT, ##__VA_ARGS__)
#define LOG_DEBUG(TAG, FMT, ...)            LOG_AT_(TAG, 'D', MASK_D, "", FMT, ##__VA_ARGS__)
#define LOG_INFO(TAG, FMT, ...)             LOG_AT_(TAG, 'I', MASK_I, "", FMT, ##__VA_ARGS__)
#define LOG_WARN(TAG, FMT, ...)             LOG_AT_(TAG, 'W', MASK_W, "", FMT, ##__VA_ARGS__)
#define LOG_ERROR(TAG, FMT, ...)            LOG_AT_(TAG, 'E', MASK_E, "", FMT, ##__VA_ARGS__)

#define LOG_S_VERBOSE(TAG, SEC, FMT, ...)   LOG_AT_(TAG, 'V', MASK_V, SEC, FMT, ##__VA_ARGS__)
#define LOG_S_DEBUG(TAG, SEC, FMT, ...)     LOG_AT_(TAG, 'D', MASK_D, SEC, FMT, ##__VA_ARGS__)
#define LOG_S_INFO(TAG, SEC, FMT, ...)      LOG_AT_(TAG, 'I', MASK_I, SEC, FMT, ##__VA_ARGS__)
#define LOG_S_WARN(TAG, SEC, FMT, ...)      LOG_AT_(TAG, 'W', MASK_W, SEC, FMT, ##__VA_ARGS__)
#define LOG_S_ERROR(TAG, SEC, FMT, ...)     LOG_AT_(TAG, 'E', MASK_E, SEC, FMT, ##__VA_ARGS__)

#endif
