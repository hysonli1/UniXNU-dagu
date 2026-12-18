/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* dagu S3-FastRPC Wave 1B: the SLPI FastRPC engine and its reverse `apps_std` file service.
 *
 * What this is for. S3-0 proved the SLPI/SSC boots and that QRTR announces the sensor name
 * service; S3-1 Wave 2 proved the SEE/QMI path can list SUIDs. Neither brings the *Sensors*
 * protection domain up: that needs FastRPC's own control traffic on the second GLINK channel
 * ("fastrpcglink-apps-dsp"), and the sensor PD only starts streaming once its registry is
 * readable. The DSP's sns_reg therefore calls *back* into the application processor for its
 * files, and this module is the thing that answers:
 *
 *   sensorspd --(INIT_ATTACH_SNS)--> attach to PD 2
 *             --(remotectl_open)--> open "adsp_default_listener"
 *             --(register + init2)--> hand the DSP a reverse-RPC listener
 *             --(next2 loop)--> pull one queued reverse request at a time and service it
 *                               from DaguSlpiHexFs (49 frozen config files + a 128 KiB RAM
 *                               registry overwrite layer).
 *
 * Everything runs on one kernel thread (the caller's console command returns immediately, so
 * the USB CDC/usbmux console is never blocked for a single millisecond), and that thread is
 * the only writer of the FastRPC channel state.
 *
 * Why the bridge functions live in DaguSlpiProbe.h: DaguSlpiProbe.cpp owns the one SLPI-side
 * QcomGlink and its two channels ("IPCRTR" for QRTR/SEE, "fastrpcglink-apps-dsp" for this
 * engine), so the FastRPC engine must not open its own link -- two qcom_glink_init() calls on
 * the same SMEM FIFO pair would zero the descriptor under a live channel. The four bridge
 * entry points (ensure_booted / open_fastrpc / send_fastrpc / poll) are the whole contract,
 * and DaguSlpiProbe.cpp serialises all of them with its own link gate.
 *
 * Zero static constructors, zero floating point, one allocation (the page-aligned DMA
 * descriptor Step 2 needs) and no libc beyond memcpy/strlen. The status record is a POD so the
 * console can print it without touching hardware, and its accessors are weak-defined in the
 * hub so a build that drops this file still links. */
#ifndef DAGU_SLPI_FASTRPC_H
#define DAGU_SLPI_FASTRPC_H

#include "types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The status line's `last="..."` field: the one file operation the DSP asked for most
 * recently. 64 bytes is enough for an absolute registry path plus its mode. */
#define DAGU_SLPI_FASTRPC_LAST_BYTES 64u

/* The handshake's six observable stages, in the order the worker thread walks them. */
#define DAGU_SLPI_FASTRPC_STAGE_IDLE     0u
#define DAGU_SLPI_FASTRPC_STAGE_SMMU     1u  /* Step 1: the three compute SIDs are bypassed */
#define DAGU_SLPI_FASTRPC_STAGE_DMA      2u  /* Step 2: the < 4 GiB DMA pool exists         */
#define DAGU_SLPI_FASTRPC_STAGE_GLINK    3u  /* Step 3: the channel is up                   */
#define DAGU_SLPI_FASTRPC_STAGE_ATTACH   4u  /* Step 4: INIT_ATTACH_SNS retval landed       */
#define DAGU_SLPI_FASTRPC_STAGE_LISTENER 5u  /* Step 4: open + register + init2 done        */
#define DAGU_SLPI_FASTRPC_STAGE_SERVING  6u  /* Step 5: the next2 reverse loop is running   */
#define DAGU_SLPI_FASTRPC_STAGE_STOPPED  7u  /* stop flag seen: the loop left              */
#define DAGU_SLPI_FASTRPC_STAGE_FAILED   8u  /* a step above could not complete, see rc    */

/* Everything the console's one summary line prints, as a snapshot. Read it, never write it. */
typedef struct DaguSlpiFastRpcStatus {
    UINT32 running;        /* the worker thread exists (not necessarily finished its steps) */
    UINT32 up;             /* the "fastrpcglink-apps-dsp" channel reported up */
    UINT32 stage;          /* DAGU_SLPI_FASTRPC_STAGE_* */
    INT32  rc;             /* the step's own return code (the DSP's or ours) */

    /* Step 1: the three sdsprpc compute context banks. */
    UINT32 smmuSids;       /* how many of 0x541 / 0x542 / 0x543 are bypassed */
    UINT32 smmuReused;     /* ... of those, how many were adopted from firmware */
    BOOL   smmuOk;         /* all three attached */

    /* Step 2: the DMA pool. */
    UINT32 dmaBytes;
    UINT32 dmaInPool;      /* qcom_fastrpc_pa_in_iova_pool() said the whole run is in window */

    /* Step 4: the handshake. */
    UINT32 pd;             /* QCOM_FASTRPC_PD_SENSORS */
    INT32  attachRc;       /* our send/transport rc for INIT_ATTACH_SNS (0 = completed) */
    INT32  attachRetval;   /* ... and the DSP's own retval for it */
    UINT32 attachV2;       /* the reply carried the 24-byte rspv2 tail */
    UINT32 lisHandle;      /* remotectl_open("adsp_default_listener") -> the dynamic handle */
    INT32  openRc;         /* ... its retval */
    INT32  registerRc;     /* adsp_default_listener_register() retval */
    INT32  init2Rc;        /* adsp_listener_init2() retval */

    /* Step 5: the reverse-RPC counters. */
    UINT32 next2;          /* next2 invocations that returned a fresh request */
    UINT32 next2Errors;    /* ... that returned a non-zero retval */
    UINT32 opens;          /* fopen_with_env (and fopen) */
    UINT32 reads;          /* fread */
    UINT32 writes;         /* fwrite */
    UINT32 seeks;          /* fseek / ftell / flen */
    UINT32 stats;          /* stat */
    UINT32 dirs;           /* opendir / readdir / closedir / mkdir */
    UINT32 errs;           /* every AEE_* we handed back */
    CHAR8  last[DAGU_SLPI_FASTRPC_LAST_BYTES];
} DaguSlpiFastRpcStatus;

/* Starts the engine on a kernel thread and returns at once. Returns DaguSlpiOk when the
 * thread was started, DaguSlpiBusy when one is already running (idempotent start: a second
 * call on a live engine is Busy, not an error the console must explain), DaguSlpiNoKernel
 * without the XNU record, or the kernel_thread_start failure. */
INT32 dagu_slpi_fastrpc_start(VOID);

/* Asks the loop to leave (checked once per next2 round, never mid-invoke). The thread then
 * tears the engine down and exits; a later start() is allowed. Returns DaguSlpiOk. */
INT32 dagu_slpi_fastrpc_stop(VOID);

/* TRUE while the worker thread is alive. */
BOOL dagu_slpi_fastrpc_busy(VOID);

/* Copies a snapshot into *out. DaguSlpiOk, or DaguSlpiArgument for a null pointer. Before the
 * first start the copy is all zero with stage = IDLE: "not started", not "failed". */
INT32 dagu_slpi_fastrpc_get_status(DaguSlpiFastRpcStatus *out);

#ifdef __cplusplus
}
#endif

#endif /* DAGU_SLPI_FASTRPC_H */
