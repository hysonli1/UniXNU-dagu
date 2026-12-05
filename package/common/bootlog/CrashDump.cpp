// SPDX-License-Identifier: BSD-2-Clause-Patent
// CrashDump: copy one userspace crash report (.ips) off the (encrypted) Data
// volume into the plaintext BootLog slot area, so a boot loop is still
// diagnosable from TWRP.
//
// Why this exists: /private/var/mobile/Library/Logs/CrashReporter lives on the
// APFS Data volume. TWRP cannot read it (encrypted), the running kernel can
// (VFS). package/common/bootlog/BootLog.cpp already reserves 16 blocks (64 KiB) at
// slot_first = LogMsgFirst + LogMsgBlocks = 257 and never writes them
// (slot_count = 0); this file fills that hole with one crash report so the
// existing `dd` of the log window carries it out.
//
// Opt-in: boot arg `dagu-dump-crashes=1`. One run per boot, at uptime >= 60 s
// (by then launchd/backboardd have produced their crash reports). Every path
// taken and every failure goes to IOLog, i.e. into the same window's message
// area, so the next decode shows how far the copier got.
//
// Kernel-only: the host build has neither KERNEL nor DAGU_GPU_KERNEL and gets
// the empty stub at the bottom, so package/ still compiles outside the kernel
// (see the tools/forensics/bootlog-tools/hosted harness).
//
// Kernel memory: the 60 KiB record buffer and the 8 KiB dirent buffer are
// IOMalloc'ed, never on the 16 KiB kernel stack.

#if defined(DAGU_GPU_KERNEL) || defined(KERNEL)

#include <kern/startup.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <sys/vnode.h>
#include <sys/vnode_if.h>
#include <sys/uio.h>
#include <sys/dirent.h>
#include <sys/fcntl.h>
#include <string.h>
#include <pexpert/pexpert.h>
// Kernel file I/O through VFS is C; keep the IOKit/libkern bits C-linkage, as
// package/common/bootlog/BootLog.cpp does (IOLib.h's ffs/fls clash with misc_protos.h).
extern "C" {
int snprintf(char *, unsigned long, const char *, ...) __printflike(3, 4);
typedef int kern_return_t;
typedef struct thread *thread_t;
kern_return_t kernel_thread_start(void (*)(void *, wait_result_t), void *, thread_t *);
void thread_deallocate(thread_t);
void thread_set_thread_name(thread_t, const char *);
struct _opaque_pthread_t;
void *IOMallocAligned(vm_size_t size, vm_size_t alignment);
void IOFree(void *address, vm_size_t size);
void IOSleep(unsigned milliseconds);
void IOLog(const char *format, ...) __printflike(1, 2);
}

// package/common/bootlog/BootLog.cpp: write BYTES from BUF into the slot area (slot_first),
// then commit slot_count/slots_written/diag_* and the header block. Weak so
// this file links into a kernel that predates the slot publisher.
extern "C" int boot_log_slot_publish(const void *buf, uint32_t bytes, uint32_t payload_bytes,
                                     const char *tag, uint32_t *blocks_out) __attribute__((weak_import));

enum {
	CrashAfterSeconds = 60,   // 用户态崩溃在这之前早就发生了；60 s 是"第一轮跑完"的安全余量
	CrashSlotBlock = 4096,
	// slot 区共 16 个块（BootLog.cpp: h.slot_blocks = 16）；只占前 15 块 = 60 KiB，
	// 留一块余量，和设计说明里的 60 KiB 上限一致。
	CrashRecordBlocks = 15,
	CrashRecordBytes = CrashRecordBlocks * CrashSlotBlock,   // 61440
	CrashNameBytes = 64,      // slot 开头 64 字节放 "name=<basename>"
	CrashPayloadCap = CrashRecordBytes - CrashNameBytes,     // 61376
	CrashMarkerReserve = 64,  // "\n...[truncated <20 digits> bytes]\n" <= 44 B
	CrashNameMax = 192,
	CrashPathBytes = 320,
	CrashEntriesBytes = 8192,
	CrashKinds = 3,
	CrashMaxCandidates = 64,   // 每次启动最多做 64 次候选 stat，避免卡在超大目录上
};

// 优先级即数组顺序：backboardd 的 .ips > 任意 .ips > 任意 .panic。
// 前三条按任务给定的 iOS 位置；第 4 条是 Data 卷的裸路径，用来绕过 firmlink/符号链接
// 层面的意外（vnode_lookup 会跟随符号链接，这里仍然按顺序退让）。
static const char *const crash_dirs[] = {
	"/private/var/mobile/Library/Logs/CrashReporter",
	"/var/mobile/Library/Logs/CrashReporter",
	"/private/var/mobile/Library/Logs/DiagnosticReports",
	"/System/Volumes/Data/private/var/mobile/Library/Logs/CrashReporter",
};
static const unsigned crash_dir_count = sizeof crash_dirs / sizeof crash_dirs[0];

struct crash_pick {
	char name[CrashNameMax];
	char path[CrashPathBytes];
	uint64_t mtime;
	uint64_t size;
	int found;
};

static struct crash_pick crash_picks[CrashKinds];
static volatile int crash_armed;
static volatile int crash_running;

// CNTPCT 是 ARM 通用计数器，从复位起自由运行（package/common/bootlog/BootLog.cpp 也用它算 uptime）。
static unsigned crash_uptime_s(void) {
	uint64_t freq = 0, count = 0;
	__asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
	__asm__ volatile("mrs %0, cntpct_el0" : "=r"(count));
	if (!freq) {
		freq = 19200000;   // 与 BootLog.cpp 的保守值一致
	}
	return (unsigned)(count / freq);
}

static int crash_ends_with(const char *s, const char *suffix) {
	const unsigned long a = strlen(s), b = strlen(suffix);
	return a >= b && !strcmp(s + a - b, suffix);
}

static int crash_wanted(int kind, const char *name) {
	if (!name[0] || name[0] == '.') {
		return 0;   // "." ".." 和隐藏文件
	}
	if (kind == 0) {
		return !strncmp(name, "backboardd", 10) && crash_ends_with(name, ".ips");
	}
	if (kind == 1) {
		return crash_ends_with(name, ".ips");
	}
	return crash_ends_with(name, ".panic");
}

// 同一 kind 里保留 mtime 最新的一份；mtime 拿不到（或相同）时用名字降序做确定性的次级判据，
// 这样重复扫描不会随目录顺序抖动。
static void crash_consider(int kind, const char *dir, const char *name, vfs_context_t ctx) {
	struct crash_pick *pick = &crash_picks[kind];
	char path[CrashPathBytes];
	const int length = snprintf(path, sizeof path, "%s/%s", dir, name);
	if (length <= 0 || (unsigned long)length >= sizeof path) {
		IOLog("[dagu] crashdump: path too long: %s/%s\n", dir, name);
		return;
	}
	vnode_t vp = NULLVP;
	uint64_t mtime = 0, size = 0;
	if (!vnode_lookup(path, 0, &vp, ctx)) {
		struct vnode_attr va;
		VATTR_INIT(&va);
		VATTR_WANTED(&va, va_modify_time);
		VATTR_WANTED(&va, va_data_size);
		if (!vnode_getattr(vp, &va, ctx)) {
			if (VATTR_IS_SUPPORTED(&va, va_modify_time)) {
				mtime = (uint64_t)va.va_modify_time.tv_sec;
			}
			if (VATTR_IS_SUPPORTED(&va, va_data_size)) {
				size = va.va_data_size;
			}
		}
		vnode_put(vp);
	}
	if (pick->found && (mtime < pick->mtime || (mtime == pick->mtime && strcmp(name, pick->name) <= 0))) {
		return;
	}
	memcpy(pick->name, name, strlen(name) + 1);
	memcpy(pick->path, path, (size_t)length + 1);
	pick->mtime = mtime;
	pick->size = size;
	pick->found = 1;
}

// 列 DIR 的目录项。VNOP_READDIR（bsd/sys/vnode_if.h:1030，KPI 实现在 bsd/vfs/kpi_vfs.c:5325）
// 是内核里唯一能列目录的入口：vnode_iterate() 遍历的是"某个 mount 的 vnode 缓存"
// （bsd/sys/vnode.h:2170，首参 struct mount *），列不出目录。
static int crash_scan_dir(const char *dir, uint8_t *entries, uint32_t entries_bytes, vfs_context_t ctx) {
	vnode_t dvp = NULLVP;
	int error = vnode_lookup(dir, 0, &dvp, ctx);
	if (error) {
		IOLog("[dagu] crashdump: dir %s: lookup err %d\n", dir, error);
		return error;
	}
	error = VNOP_OPEN(dvp, FREAD, ctx);
	if (error) {
		IOLog("[dagu] crashdump: dir %s: open err %d\n", dir, error);
		vnode_put(dvp);
		return error;
	}
	unsigned found = 0;
	off_t offset = 0;
	// 64 轮上限：万一某个文件系统不推进 offset，这里也不能把启动挂死。
	int eof = 0;
	for (unsigned pass = 0; !eof && pass < 64; ++pass) {
		uio_t uio = uio_create(1, offset, UIO_SYSSPACE, UIO_READ);
		if (!uio) {
			error = ENOMEM;
			break;
		}
		uio_addiov(uio, CAST_USER_ADDR_T(entries), entries_bytes);
		int count = 0;
		error = VNOP_READDIR(dvp, uio, VNODE_READDIR_EXTENDED, &eof, &count, ctx);
		uint32_t filled = entries_bytes - (uint32_t)uio_resid(uio);
		offset = uio_offset(uio);
		uio_free(uio);
		if (error || !filled) {
			break;
		}
		for (uint32_t at = 0; at + (uint32_t)__builtin_offsetof(struct direntry, d_name) < filled;) {
			const struct direntry *entry = (const struct direntry *)(entries + at);
			if (!entry->d_reclen || at + entry->d_reclen > filled) {
				error = EINVAL;
				break;
			}
			at += entry->d_reclen;
			if (!entry->d_ino || !entry->d_namlen || entry->d_namlen >= CrashNameMax) {
				continue;
			}
			char name[CrashNameMax];
			memcpy(name, entry->d_name, entry->d_namlen);
			name[entry->d_namlen] = 0;
			for (int kind = 0; kind < CrashKinds; ++kind) {
				if (!crash_wanted(kind, name)) {
					continue;
				}
				if (found < CrashMaxCandidates) {
					crash_consider(kind, dir, name, ctx);   // 每个候选要 lookup+getattr，设上限
				}
				found++;
			}
		}
	}
	VNOP_CLOSE(dvp, FREAD, ctx);
	vnode_put(dvp);
	if (error) {
		IOLog("[dagu] crashdump: dir %s: readdir err %d\n", dir, error);
	} else {
		IOLog("[dagu] crashdump: dir %s: %u candidate(s)\n", dir, found);
	}
	return error;
}

// 读一份报告到 payload。返回 0 且 *payload_bytes 为 0 表示"文件是空的"。
static int crash_read(const char *path, uint8_t *payload, uint32_t cap, uint32_t *payload_bytes) {
	vfs_context_t ctx = vfs_context_current();
	vnode_t vp = NULLVP;
	// vnode_open + vn_rdwr + vnode_close 是本树读 APFS Data 卷文件的现成写法
	// （bsd/kern/kern_exec.c:7342 打开，:7331 读，:7352 关闭）。
	int error = vnode_open(path, FREAD | O_NOFOLLOW, 0, 0, &vp, ctx);
	if (error) {
		return error;
	}
	struct vnode_attr va;
	VATTR_INIT(&va);
	VATTR_WANTED(&va, va_data_size);
	error = vnode_getattr(vp, &va, ctx);
	uint64_t size = 0;
	if (error) {
		IOLog("[dagu] crashdump: getattr %s err %d\n", path, error);
		vnode_close(vp, FREAD, ctx);
		return error;
	}
	if (VATTR_IS_SUPPORTED(&va, va_data_size)) {
		size = va.va_data_size;
	}
	if (!size) {
		vnode_close(vp, FREAD, ctx);
		return EINVAL;
	}
	const uint32_t want = size > cap ? cap : (uint32_t)size;
	int resid = 0;
	// ioflg=IO_NOAUTH：内核读，跳过 MACF 的 read 检查，与本树自己的 Data 卷读路径一致
	// （kern_exec.c:7331）。IO_NODELOCKED 在这里**不能**用：vnode_open 只持 io 引用，
	// 并不持 vnode 锁（bsd/sys/vnode.h:2143）。
	error = vn_rdwr(UIO_READ, vp, (caddr_t)payload, (int)want, 0, UIO_SYSSPACE, IO_NOAUTH,
	                vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));
	vnode_close(vp, FREAD, ctx);
	if (error) {
		IOLog("[dagu] crashdump: read %s err %d\n", path, error);
		return error;
	}
	uint32_t got = want;
	if (resid > 0) {
		got = (uint32_t)resid < want ? want - (uint32_t)resid : 0;
	}
	if (size > got) {
		// 截断：保留 CrashMarkerReserve 字节给尾部标记，标记最长 44 字节。
		uint32_t kept = got;
		if (kept > cap - CrashMarkerReserve) {
			kept = cap - CrashMarkerReserve;
		}
		char mark[CrashMarkerReserve + 16];
		int n = snprintf(mark, sizeof mark, "\n...[truncated %llu bytes]\n",
		                 (unsigned long long)(size - kept));
		if (n <= 0) {
			*payload_bytes = kept;
		} else {
			const uint32_t length = (uint32_t)n;
			if (kept + length > cap) {
				kept = cap - length;
			}
			memcpy(payload + kept, mark, length);
			*payload_bytes = kept + length;
		}
		IOLog("[dagu] crashdump: %s size %llu > %u, kept %u\n", path,
		      (unsigned long long)size, cap, *payload_bytes);
	} else {
		*payload_bytes = got;
	}
	return 0;
}

static void crash_name_record(uint8_t *record, const char *name) {
	// "name=<basename>" 占 slot 区开头 64 字节，NUL 补齐；正文从 +64 开始。
	// 解码侧用"第一个 NUL 之前"切正文，和 decode-window.py 处理 slot 的方式一致。
	if (snprintf((char *)record, CrashNameBytes, "name=%s", name) < 0) {
		record[0] = 0;
	}
}


static void crash_run(void) {
	vfs_context_t ctx = vfs_context_current();
	uint8_t *record = (uint8_t *)IOMallocAligned(CrashRecordBytes, CrashSlotBlock);
	uint8_t *entries = (uint8_t *)IOMallocAligned(CrashEntriesBytes, CrashSlotBlock);
	if (!record || !entries) {
		IOLog("[dagu] crashdump: out of memory (record %p entries %p)\n", record, entries);
		if (record) {
			IOFree(record, CrashRecordBytes);
		}
		if (entries) {
			IOFree(entries, CrashEntriesBytes);
		}
		return;
	}
	for (unsigned at = 0; at < crash_dir_count; ++at) {
		(void)crash_scan_dir(crash_dirs[at], entries, CrashEntriesBytes, ctx);
	}
	struct crash_pick *pick = NULL;
	int kind = -1;
	for (int at = 0; at < CrashKinds; ++at) {
		if (crash_picks[at].found) {
			pick = &crash_picks[at];
			kind = at;
			break;
		}
	}
	if (!pick) {
		IOLog("[dagu] crashdump: no .ips/.panic in %u directories\n", crash_dir_count);
		IOFree(record, CrashRecordBytes);
		IOFree(entries, CrashEntriesBytes);
		return;
	}
	IOLog("[dagu] crashdump: pick[%d] %s (%llu bytes, mtime %llu)\n", kind, pick->path,
	      (unsigned long long)pick->size, (unsigned long long)pick->mtime);
	memset(record, 0, CrashRecordBytes);
	crash_name_record(record, pick->name);
	uint32_t payload = 0;
	int error = crash_read(pick->path, record + CrashNameBytes, CrashPayloadCap, &payload);
	if (error || !payload) {
		IOLog("[dagu] crashdump: nothing usable from %s (err %d, %u bytes)\n", pick->path, error, payload);
	} else if (!&boot_log_slot_publish) {
		IOLog("[dagu] crashdump: slot publisher missing, %u bytes dropped\n", payload);
	} else {
		uint32_t blocks = 0;
		const uint32_t bytes = CrashNameBytes + payload;
		if (boot_log_slot_publish(record, bytes, payload, "crashdump", &blocks)) {
			IOLog("[dagu] crashdump: slot written %u bytes (%u blocks), payload %u\n", bytes, blocks, payload);
		} else {
			IOLog("[dagu] crashdump: slot write failed, %u bytes\n", bytes);
		}
	}
	IOFree(record, CrashRecordBytes);
	IOFree(entries, CrashEntriesBytes);
}

static void crash_thread(void *arg, wait_result_t result) {
	(void)arg;
	(void)result;
	thread_set_thread_name(current_thread(), "crash_dump");
	// 等到 uptime >= 60 s：launchd/backboardd 已经跑过一轮，CrashReporter 里才有 .ips。
	while (crash_uptime_s() < CrashAfterSeconds) {
		IOSleep(1000);
	}
	crash_run();
}

// Called once by package/common/bootlog/BootLog.cpp boot_log_tick(), before it checks log=1, so the
// copier works even when the message writer is off (it opens the window itself).
extern "C" void crash_dump_tick(unsigned now) {
	(void)now;
	if (crash_armed) {
		return;
	}
	crash_armed = 1;
	uint32_t mode = 0;
	if (!PE_parse_boot_argn("dagu-dump-crashes", &mode, sizeof mode) || mode != 1) {
		return;
	}
	if (crash_running) {
		return;
	}
	crash_running = 1;
	thread_t thread = NULL;
	if (kernel_thread_start(crash_thread, nullptr, &thread) != KERN_SUCCESS) {
		IOLog("[dagu] crashdump: thread start failed\n");
		return;
	}
	IOLog("[dagu] crashdump: armed, dumps at uptime %us\n", (unsigned)CrashAfterSeconds);
	thread_deallocate(thread);
}

#else  /* !DAGU_GPU_KERNEL && !KERNEL: host build, nothing to do */

extern "C" void crash_dump_tick(unsigned now) {
	(void)now;
}

#endif
