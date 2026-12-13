// SPDX-License-Identifier: GPL-2.0-only
/*
 * DaguVideoEntry.cpp - boot-argument entry, `video.*` console family, and the static
 * device instance.
 *
 * TWO HALVES, ONE FILE, ON PURPOSE
 *   The boot path and the console have to agree on exactly one thing: the state of the
 *   one Iris2Device.  Splitting them across TUs would mean exporting that state.  The
 *   only kernel-specific code here is the boot-argument read (guarded), so the console
 *   half is exercisable on the host unchanged.
 *
 * STATIC-FREE INITIALISATION
 *   Every file-scope object below is a POD with a constant initialiser or none at all,
 *   so this archive contributes no _GLOBAL__sub_I_ / __mod_init_func entry to the kext.
 *   Iris2Device itself is an aggregate for the same reason (see Iris2Device.h).
 *
 * CONSOLE CONVENTIONS (copied from package/Bluetooth/DaguBtProbe.cpp)
 *   `out(ctx, line)` receives one CRLF-terminated line at a time and may be called any
 *   number of times per command; the handler returns 1 only for `video.*` so the USB
 *   console can keep walking its handler list.
 */
#include "DaguVideoEntry.h"

#include <stdarg.h>
#include <string.h>

#if defined(DAGU_VIDEO_HOST_TEST)
#include <stdio.h>
#else
extern "C" {
int snprintf(char* out, UINTN size, const char* format, ...);
int vsnprintf(char* out, UINTN size, const char* format, va_list ap);
}
// `boolean_t PE_parse_boot_argn(const char *, VOID*, int)` (pexpert/pexpert.h:347).
// Declared with the official return type: under extern "C" a BOOL/UINT32 spelling cannot
// be overloaded, and the wrong one fails to compile - the same note A650Irq.cpp carries.
extern "C" int PE_parse_boot_argn(const char* arg_string, VOID* arg_ptr, int max_arg);
#endif

namespace dagu_video {
namespace {

// --- file-scope state: all POD, all .bss -----------------------------------
Iris2Device g_device;
SelfTestResult g_selftest;
UINT32 g_mask = 0u;
UINT32 g_bypass = 0u;
UINT32 g_late_start_runs = 0u;
UINT32 g_selftest_valid = 0u;
UINT32 g_device_ready = 0u;

const char* DeviceStateName(UINT32 s) {
  switch (s) {
    case state::kIdle: return "idle";
    case state::kOpened: return "opened";
    case state::kConfigured: return "configured";
    case state::kBuffered: return "buffered";
    case state::kLoaded: return "loaded";
    case state::kRunning: return "running";
    case state::kError: return "error";
    default: return "?";
  }
}

// --- console line emitter --------------------------------------------------
void Emit(void (*out)(VOID*, const char*), VOID* ctx, const char* format, ...) {
  if (out == nullptr) return;
  char line[224];
  va_list args;
  va_start(args, format);
  vsnprintf(line, sizeof(line), format, args);
  va_end(args);
  out(ctx, line);
}

// --- device bootstrap ------------------------------------------------------
// Installs the kernel transport the first time it is needed.  On the host the factory
// returns false, which is correct: the test installs its own transport through Device().
BOOL EnsureDevice() {
  if (g_device_ready != 0u) return g_device.hw_present();
  HwTransport transport;
  memset(&transport, 0, sizeof(transport));
  if (!BuildKernelTransport(&transport, g_bypass)) {
    g_device.Init(nullptr, nullptr, nullptr);
    g_device_ready = 1u;
    return false;
  }
  g_device.Init(&transport, nullptr, nullptr);
  g_device_ready = 1u;
  return true;
}

// `video.bringup` and the boot path share this so there is exactly one definition of
// "bring the core up".
INT32 BringUp() {
  if (!EnsureDevice()) {
    g_device.Log("bringup: no hardware transport (host build or missing pieces)");
    return kDevErrNoTransport;
  }
  if ((g_mask & 4u) != 0u) g_device.SetVerbose(true);
  if (g_device.booted()) return kDevOk;
  return g_device.Boot();
}

void SetSelfTestResult(INT32 rc) {
  (void)rc;
  g_selftest_valid = 1u;
}

}  // namespace

Iris2Device* Device() {
  if (g_device_ready == 0u) (void)EnsureDevice();
  return &g_device;
}

UINT32 BootMask() { return g_mask; }
UINT32 SmmuBypass() { return g_bypass; }
void SetBootMask(UINT32 mask, UINT32 smmu_bypass) {
  g_mask = mask;
  g_bypass = smmu_bypass;
}
const SelfTestResult* LastSelfTest(BOOL* ever_ran) {
  if (ever_ran != nullptr) *ever_ran = (g_selftest_valid != 0u);
  return &g_selftest;
}
UINT32 LateStartRuns() { return g_late_start_runs; }

}  // namespace dagu_video

// ---------------------------------------------------------------------------
// Boot entry
// ---------------------------------------------------------------------------
extern "C" void dagu_video_late_start(void) {
  using namespace dagu_video;
  g_late_start_runs++;

  UINT32 mask = g_mask;
  UINT32 bypass = g_bypass;
#if !defined(DAGU_VIDEO_HOST_TEST)
  {
    UINT32 value = 0u;
    if (PE_parse_boot_argn("dagu-video", &value, sizeof(value))) mask = value;
    value = 0u;
    if (PE_parse_boot_argn("dagu-video-smmu-bypass", &value, sizeof(value))) bypass = value;
  }
#endif
  g_mask = mask;
  g_bypass = bypass ? 1u : 0u;

  Iris2Device* device = Device();
  if (mask == 0u) {
    // The default.  Nothing is mapped, no rail is voted, no register is read.
    device->Log("idle (dagu-video=0; use `video.bringup` to run it on demand)");
    return;
  }
  if ((mask & 1u) == 0u && (mask & 2u) == 0u) {
    // bit2 alone means "verbose, but do not boot" - accept it and say so.
    device->Log("verbose-only (dagu-video=0x%x); no bring-up requested", (unsigned)mask);
    device->SetVerbose(true);
    return;
  }
  device->SetVerbose((mask & 4u) != 0u);
  device->Log("late_start mask=0x%x smmu_bypass=%u", (unsigned)mask, (unsigned)g_bypass);

  const INT32 rc = BringUp();
  if (rc != kDevOk) {
    device->Log("late_start: bring-up failed rc=%d", (int)rc);
    return;
  }
  if ((mask & 2u) != 0u) {
    const INT32 src = RunH264SelfTest(device, &g_selftest);
    (void)src;
    SetSelfTestResult(src);
  }
  device->Log("late_start: done");
}

// ---------------------------------------------------------------------------
// `video.*` console family
// ---------------------------------------------------------------------------
namespace dagu_video {
namespace {

void PrintStatus(void (*out)(VOID*, const char*), VOID* ctx) {
  Iris2Device* d = dagu_video::Device();
  const DeviceStats& stats = d->counters();
  Emit(out, ctx, "[vid] bootarg dagu-video=0x%x bypass=%u late_start=%u selftest=%u\r\n",
       (unsigned)dagu_video::BootMask(), (unsigned)dagu_video::SmmuBypass(),
       (unsigned)dagu_video::LateStartRuns(), (unsigned)g_selftest_valid);
  Emit(out, ctx, "[vid] state booted=%u pc_ready=%u ctrl_status=0x%08x ctrl_err=0x%08x "
                 "version=\"%s\"\r\n",
       (unsigned)(d->booted() ? 1u : 0u), (unsigned)d->pc_ready_seen,
       (unsigned)stats.ctrl_status_boot, (unsigned)stats.ctrl_status_error,
       (d->version()[0] != '\0') ? d->version() : "none");
  Emit(out, ctx, "[vid] hfi cmd=%u msg=%u dbg=%u timeouts=%u sys_init=%u err=%u "
                 "sess_init=%u last_err=0x%x\r\n",
       (unsigned)stats.cmd_sent, (unsigned)stats.msg_read, (unsigned)stats.dbg_read,
       (unsigned)stats.queue_timeouts, (unsigned)stats.sys_init_done,
       (unsigned)stats.sys_init_error, (unsigned)stats.session_init_done,
       (unsigned)stats.last_error);
  // Decoder/encoder capabilities the firmware advertised in SYS_INIT_DONE.  A zero
  // `dec` with valid=0 means the firmware did not report them (older build or a failed
  // SYS_INIT), which is exactly what a bring-up reader needs to tell apart.
  Emit(out, ctx, "[vid] caps valid=%u dec=0x%08x enc=0x%08x max_sess=%u\r\n",
       (unsigned)((d->sys_caps.has_codec_supported != false ||
                   d->sys_caps.has_max_sessions != false)
                      ? 1u
                      : 0u),
       (unsigned)d->sys_caps.dec_codecs, (unsigned)d->sys_caps.enc_codecs,
       (unsigned)d->sys_caps.max_sessions);
  Emit(out, ctx, "[vid] sess sid=%u state=%s codec=0x%x %ux%u frame=%ux%u out=%u x %u\r\n",
       (unsigned)d->sid, DeviceStateName(d->session_state),
       (unsigned)d->codec, (unsigned)d->width, (unsigned)d->height,
       (unsigned)d->frame_width, (unsigned)d->frame_height, (unsigned)d->out_count,
       (unsigned)d->out_size);
  Emit(out, ctx, "[vid] irq intid=%u attached=%u count=%u ack=%u spurious=%u wd=%u\r\n",
       (unsigned)stats.irq_intid, (unsigned)stats.irq_attached, (unsigned)stats.irq_count,
       (unsigned)stats.irq_ack, (unsigned)stats.irq_spurious,
       (unsigned)stats.irq_watchdog);
  Emit(out, ctx, "[vid] frames ebd=%u fbd=%u seq=%u insuff=%u last=%ux%u filled=%u "
                 "pic=0x%x flags=0x%08x\r\n",
       (unsigned)stats.ebd, (unsigned)stats.fbd, (unsigned)stats.seq_changed,
       (unsigned)stats.seq_changed_insufficient, (unsigned)stats.fbd_width,
       (unsigned)stats.fbd_height, (unsigned)stats.fbd_filled,
       (unsigned)stats.fbd_picture_type, (unsigned)stats.fbd_flags);
  if (g_selftest_valid != 0u) {
    Emit(out, ctx, "[vid] selftest %s frames=%u %ux%u y_crc=0x%08x y_nonzero=%u "
                   "uv_crc=0x%08x uv_nonzero=%u seq=%u ms=%u reason=\"%s\"\r\n",
         g_selftest.pass != 0u ? "PASS" : "FAIL", (unsigned)g_selftest.frames,
         (unsigned)g_selftest.width, (unsigned)g_selftest.height,
         (unsigned)g_selftest.y_crc32, (unsigned)g_selftest.y_nonzero,
         (unsigned)g_selftest.uv_crc32, (unsigned)g_selftest.uv_nonzero,
         (unsigned)g_selftest.seq_changes, (unsigned)g_selftest.elapsed_ms,
         g_selftest.reason);
  } else {
    Emit(out, ctx, "[vid] selftest not run (video.selftest)\r\n");
  }
}

void PrintRegs(void (*out)(VOID*, const char*), VOID* ctx) {
  Iris2Device* d = dagu_video::Device();
  const HwTransport* hw = d->transport();
  if (!d->hw_present() || hw->read32 == nullptr) {
    Emit(out, ctx, "[vid] regs unavailable: no MMIO transport (dagu-video=0?)\r\n");
    return;
  }
#if !defined(DAGU_VIDEO_HOST_TEST)
  if (d->ucregion.valid == 0u) {
    Emit(out, ctx, "[vid] regs unavailable: vidc@0x0aa00000 not powered (run video.bringup first)\r\n");
    return;
  }
#endif
  struct Row {
    UINT32 offset;
    const char* name;
  };
  static const Row kRows[] = {
      {iris2::regs::kCtrlInit, "CTRL_INIT"},
      {iris2::regs::kCtrlStatus, "CTRL_STATUS"},
      {iris2::regs::kUcRegionAddr, "UC_REGION_ADDR"},
      {iris2::regs::kUcRegionSize, "UC_REGION_SIZE"},
      {iris2::regs::kQtblAddr, "QTBL_ADDR"},
      {iris2::regs::kQtblInfo, "QTBL_INFO"},
      {iris2::regs::kSfrAddr, "SFR_ADDR"},
      {iris2::regs::kMmapAddr, "MMAP_ADDR"},
      {iris2::regs::kVersionInfo, "VERSION_INFO"},
      {iris2::regs::kCpuCsH2xSoftIntEn, "H2XSOFTINTEN"},
      {iris2::regs::kCpuCsX2Rpmh, "X2RPMh"},
      {iris2::regs::kCpuIcSoftInt, "CPU_IC_SOFTINT"},
      {iris2::regs::kWrapperIntrStatus, "WRAPPER_INTR_STATUS"},
      {iris2::regs::kWrapperIntrMask, "WRAPPER_INTR_MASK"},
  };
  Emit(out, ctx, "[vid] regs base=0x%08x ucregion_va=%p iova=0x%08x dma=0x%llx\r\n",
       (unsigned)iris2::regs::kVenusBase, d->ucregion.va, (unsigned)d->ucregion.iova,
       (unsigned long long)d->ucregion.dma);
  for (UINT32 i = 0; i < sizeof(kRows) / sizeof(kRows[0]); i += 2u) {
    const UINT32 a = hw->read32(hw->ctx, kRows[i].offset);
    if (i + 1u < sizeof(kRows) / sizeof(kRows[0])) {
      const UINT32 b = hw->read32(hw->ctx, kRows[i + 1u].offset);
      Emit(out, ctx, "[vid] reg %-20s 0x%08x   %-20s 0x%08x\r\n", kRows[i].name,
           (unsigned)a, kRows[i + 1u].name, (unsigned)b);
    } else {
      Emit(out, ctx, "[vid] reg %-20s 0x%08x\r\n", kRows[i].name, (unsigned)a);
    }
  }
  Emit(out, ctx, "[vid] queue words=%u qtbl_ready=%u\r\n", (unsigned)d->queue_words,
       (unsigned)(d->QueueTable()->ready() ? 1u : 0u));
  if (d->QueueTable()->ready()) {
    const iris2::HfiQueueHeader* q0 = d->QueueTable()->Header(iris2::kCmdQIndex);
    const iris2::HfiQueueHeader* q1 = d->QueueTable()->Header(iris2::kMsgQIndex);
    const iris2::HfiQueueHeader* q2 = d->QueueTable()->Header(iris2::kDbgQIndex);
    if (q0 && q1 && q2) {
      Emit(out, ctx, "[vid] qhdr CMD(r=%u w=%u @0x%08x) MSG(r=%u w=%u @0x%08x) DBG(r=%u w=%u @0x%08x)\r\n",
           (unsigned)q0->qhdr_read_idx, (unsigned)q0->qhdr_write_idx, (unsigned)q0->qhdr_start_addr,
           (unsigned)q1->qhdr_read_idx, (unsigned)q1->qhdr_write_idx, (unsigned)q1->qhdr_start_addr,
           (unsigned)q2->qhdr_read_idx, (unsigned)q2->qhdr_write_idx, (unsigned)q2->qhdr_start_addr);
    }
  }
}

void PrintSelfTest(void (*out)(VOID*, const char*), VOID* ctx, INT32 rc) {
  Emit(out, ctx, "[vid] selftest %s rc=%d frames=%u %ux%u y_nonzero=%u y_crc=0x%08x "
                 "uv_nonzero=%u uv_crc=0x%08x stream=%u crc=0x%08x seq=%u ms=%u "
                 "reason=\"%s\"\r\n",
       g_selftest.pass != 0u ? "PASS" : "FAIL", (int)rc, (unsigned)g_selftest.frames,
       (unsigned)g_selftest.width, (unsigned)g_selftest.height,
       (unsigned)g_selftest.y_nonzero, (unsigned)g_selftest.y_crc32,
       (unsigned)g_selftest.uv_nonzero, (unsigned)g_selftest.uv_crc32,
       (unsigned)g_selftest.stream_bytes, (unsigned)g_selftest.stream_crc32,
       (unsigned)g_selftest.seq_changes, (unsigned)g_selftest.elapsed_ms,
       g_selftest.reason);
}

// Token compare that also accepts the command ending right after the token.
BOOL Is(const char* token, const char* word) {
  const UINTN n = strlen(word);
  return strncmp(token, word, n) == 0 &&
         (token[n] == '\0' || token[n] == ' ' || token[n] == '\t');
}

}  // namespace
}  // namespace dagu_video

extern "C" BOOL dagu_video_handle_command(const char* cmd, void (*out)(VOID*, const char*),
                                          VOID* ctx) {
  using namespace dagu_video;
  if (cmd == nullptr) return false;
  while (*cmd == ' ' || *cmd == '\t') cmd++;
  if (strncmp(cmd, "video.", 6) != 0) return false;
  const char* sub = cmd + 6;

  if (Is(sub, "status")) {
    PrintStatus(out, ctx);
    return true;
  }
  if (Is(sub, "regs")) {
    PrintRegs(out, ctx);
    return true;
  }
  if (Is(sub, "bringup")) {
    const INT32 rc = BringUp();
    if (rc != kDevOk) {
      Emit(out, ctx, "[vid] bringup FAIL rc=%d\r\n", (int)rc);
    } else {
      Emit(out, ctx, "[vid] bringup ok booted=1 version=\"%s\"\r\n",
           Device()->version()[0] != '\0' ? Device()->version() : "none");
      PrintStatus(out, ctx);
    }
    return true;
  }
  if (Is(sub, "selftest")) {
    // `video.selftest` runs the 128x128 I_PCM smoke test; `video.selftest 1080p` runs the
    // real 1920x1080 H.264 stream through the same session path (Level 4.0).
    const CHAR8* arg = sub + 8;  // strlen("selftest")
    while (*arg == ' ' || *arg == '\t') arg++;
    const BOOL want_1080p = (strncmp(arg, "1080p", 5) == 0) &&
                            (arg[5] == '\0' || arg[5] == ' ' || arg[5] == '\t');
    INT32 rc = BringUp();
    if (rc != kDevOk) {
      Emit(out, ctx, "[vid] selftest skipped: bring-up rc=%d\r\n", (int)rc);
      return true;
    }
    rc = want_1080p ? RunH264SelfTest1080p(Device(), &g_selftest)
                    : RunH264SelfTest(Device(), &g_selftest);
    g_selftest_valid = 1u;
    PrintSelfTest(out, ctx, rc);
    return true;
  }
  if (Is(sub, "shutdown")) {
    const INT32 rc = Device()->Shutdown();
    Emit(out, ctx, "[vid] shutdown rc=%d booted=%u\r\n", (int)rc,
         (unsigned)(Device()->booted() ? 1u : 0u));
    return true;
  }
  // `video.` prefix but nothing we own: still claim it so the console reports an unknown
  // video command instead of silently passing it to the next handler.
  Emit(out, ctx,
       "[vid] unknown command; try video.status|regs|bringup|selftest[ 1080p]|shutdown\r\n");
  return true;
}
