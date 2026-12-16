/* types.h —— 公共基础类型（所有模块可用，C / C++ 通用）
 *
 * 只放"任何模块都可能用"的东西：宽度类型、地址、时间单位、对齐换算。
 * 领域相关类型（GPU 寄存器、MMIO 等）放各自的头。
 *
 * 与 EDK2 共存：已 include Uefi.h/Base.h 的单元可定义 SYS_HAVE_EFI_BASE_TYPES
 * 跳过基础类型段（C11/C++ 允许同类型重复 typedef，该开关用于防止两边底层类型不一致）。
 *
 * 命名约定见 package/core/Common/README.md。冲突风险高的通用名（SIZE_* 等）不提供，
 * 需要的模块在自己的头文件里定义带前缀的常量。
 */
#ifndef SYS_TYPES_H
#define SYS_TYPES_H

#include <stddef.h>
#include <stdint.h>

/* ---------------- 基础宽度类型 ---------------- */
#if !defined(SYS_HAVE_EFI_BASE_TYPES) && !defined(GPU_HAVE_EFI_BASE_TYPES)
typedef void     VOID;

typedef uint8_t  UINT8;
typedef uint16_t UINT16;
typedef uint32_t UINT32;
typedef uint64_t UINT64;

typedef int8_t   INT8;
typedef int16_t  INT16;
typedef int32_t  INT32;
typedef int64_t  INT64;

typedef size_t    UINTN;      /* 指针宽度整数：长度、地址、索引 */
typedef ptrdiff_t INTN;

typedef char     CHAR8;       /* ASCII / UTF-8 单字节。不提供 CHAR16（见下） */

/* 布尔：C 里没有内置 bool，用 _Bool（C99）；C++ 用内置 bool。
 * 与 IOKit/XNU 等已定义 BOOL/BOOLEAN 的单元冲突时，定义 SYS_NO_BOOL 跳过。 */
#if !defined(SYS_NO_BOOL)
#if defined(__cplusplus)
typedef bool     BOOL;
#else
typedef _Bool    BOOL;
#endif
#endif /* SYS_NO_BOOL */
#endif /* SYS_HAVE_EFI_BASE_TYPES */

/* 不提供 CHAR16：本项目日志与配置全是 ASCII；需要时直接用 EDK2 的 CHAR16。
 * 不提供 CHAR：Windows SDK 里 CHAR 是 char，语义歧义，统一写 CHAR8。 */

/* 浮点：内核/驱动一般不用；不需要时定义 SYS_NO_FLOAT 省掉 */
#if !defined(SYS_NO_FLOAT)
typedef float    FLOAT;
typedef double   DOUBLE;
#endif

/* ---------------- 指针 / 地址 / 时间 ---------------- */
typedef size_t    BYTES;      /* 长度、容量，单位字节 */
typedef ptrdiff_t OFFSET;     /* 可负的字节偏移 */

/* 地址：默认 uintptr_t —— 唯一保证指针↔整数无损往返的类型。
 * 想统一用 64 位整数就定义 SYS_ADDR_AS_UINT64，代价是绑定 64 位目标（下面有断言）。 */
#if defined(SYS_ADDR_AS_UINT64) || defined(GPU_ADDR_AS_UINT64)
typedef UINT64    ADDRESS;
#else
typedef uintptr_t ADDRESS;
#endif

typedef uintptr_t UINTPTR;    /* 做指针↔整数转换时一律走它 */

/* 时间单位：与系统头可能重名；不需要时定义 SYS_NO_TIME_TYPES 跳过。 */
#if !defined(SYS_NO_TIME_TYPES)
typedef UINT64    NANOS;
typedef UINT64    MICROS;
typedef UINT64    MILLIS;
typedef UINT64    FREQ_HZ;
#endif

/* ---------------- 宽度自检 ---------------- */
#if defined(__cplusplus)
static_assert(sizeof(UINT8) == 1 && sizeof(UINT16) == 2 &&
              sizeof(UINT32) == 4 && sizeof(UINT64) == 8, "fixed-width types broke");
static_assert(sizeof(ADDRESS) == sizeof(void*), "ADDRESS 与指针宽度不一致");
static_assert(sizeof(BYTES) == sizeof(void*), "BYTES 应等于指针宽度");
#else
_Static_assert(sizeof(UINT8) == 1 && sizeof(UINT16) == 2 &&
               sizeof(UINT32) == 4 && sizeof(UINT64) == 8, "fixed-width types broke");
_Static_assert(sizeof(ADDRESS) == sizeof(void*), "ADDRESS 与指针宽度不一致");
_Static_assert(sizeof(BYTES) == sizeof(void*), "BYTES 应等于指针宽度");
#endif

/* ---------------- 位操作（已存在同名宏时让给系统头，避免冲突） ----------------
 * BIT(n)   : 32 位，n < 32；BIT64(n): 64 位，n < 64。
 * MASK(lo,hi) / MASK64(lo,hi): 闭区间 [lo,hi]，要求 lo <= hi 且宽度 <= 32/64。
 * 用逻辑右移构造，宽度等于位宽时不会出现 << 32 的未定义行为。 */
#ifndef BIT
#define BIT(n)              ((UINT32)1u << (n))
#endif
#ifndef BIT64
#define BIT64(n)            ((UINT64)1u << (n))
#endif
#ifndef MASK
#define MASK(lo, hi)        ((UINT32)0xFFFFFFFFu >> (31u - ((UINT32)(hi) - (UINT32)(lo))) << (lo))
#endif
#ifndef MASK64
#define MASK64(lo, hi)      ((UINT64)~0ull >> (63u - ((UINT64)(hi) - (UINT64)(lo))) << (lo))
#endif
#ifndef ARRAY_SIZE
#define ARRAY_SIZE(a)       (sizeof(a) / sizeof((a)[0]))
#endif

/* 指针 ↔ 整数：一律经 uintptr_t 中转 */
#define PTR_TO_ADDR(p)          ((ADDRESS)(uintptr_t)(p))
#define ADDR_TO_PTR(t, type)    ((type *)(uintptr_t)(t))

/* ---------------- 对齐与单位换算 ---------------- */
static inline UINT64 AlignUp(UINT64 v, UINT64 align)
{
    return align == 0u ? v : (v + align - 1u) & ~(align - 1u);
}

static inline UINT64 AlignDown(UINT64 v, UINT64 align)
{
    return align == 0u ? v : v & ~(align - 1u);
}

#ifndef KiB
static inline UINT64 KiB(UINT64 n) { return n * 1024ull; }
#endif
#ifndef MiB
static inline UINT64 MiB(UINT64 n) { return KiB(n) * 1024ull; }
#endif
#ifndef GiB
static inline UINT64 GiB(UINT64 n) { return MiB(n) * 1024ull; }
#endif

#if !defined(SYS_NO_TIME_TYPES)
static inline NANOS MsToNs(UINT64 ms) { return ms * 1000000ull; }
static inline NANOS UsToNs(UINT64 us) { return us * 1000ull; }
#endif

#endif /* SYS_TYPES_H */
