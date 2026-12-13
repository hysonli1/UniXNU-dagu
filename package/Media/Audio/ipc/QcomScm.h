/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Secure channel manager (SCM) call encoding for the peripheral authentication service
 * (PAS) and the IPCC doorbells, as used by the ADSP bring-up.
 *
 * The calls follow the SMC64 convention: x0 carries a function id built from the owning
 * SiP and the service/command, x1 the argument-type word, then the arguments. The
 * register move itself belongs to the SMC glue; this header only holds the constants and
 * the two encoders so the host tests can check the exact words. */
#ifndef QCOM_SCM_H
#define QCOM_SCM_H

#include "types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- function id: SMC64 | SiP owner | service | command ---- */
#define QCOM_SCM_SMC64            (1u << 30)
#define QCOM_SCM_OWNER_SIP        (2u << 24)
#define QCOM_SCM_SVC_PIL          0x02u

#define QCOM_SCM_PAS_INIT_IMAGE   0x01u
#define QCOM_SCM_PAS_MEM_SETUP    0x02u
#define QCOM_SCM_PAS_AUTH_RESET   0x05u
#define QCOM_SCM_PAS_SHUTDOWN     0x06u
#define QCOM_SCM_PAS_IS_SUPPORTED 0x07u

/* ---- argument types packed into x1: count in bits 3:0, type i in bits 5+2i:4+2i ---- */
#define QCOM_SCM_VAL              0u  /* value argument */
#define QCOM_SCM_RO               1u  /* read-only buffer */
#define QCOM_SCM_RW               2u  /* read-write buffer */
#define QCOM_SCM_IRQ_UNKNOWN      2u  /* result code when the secure world was interrupted */

#define QCOM_SCM_PAS_ID_ADSP      1u

static inline UINT32 QcomScmFn(UINT32 svc, UINT32 cmd)
{
    return QCOM_SCM_SMC64 | QCOM_SCM_OWNER_SIP | ((svc & 0xffu) << 8) | (cmd & 0xffu);
}

static inline UINT32 QcomScmArgs(UINT32 count, UINT32 t0, UINT32 t1, UINT32 t2)
{
    return (count & 0xfu) | ((t0 & 3u) << 4) | ((t1 & 3u) << 6) | ((t2 & 3u) << 8);
}

/* ---- IPCC doorbell register offsets (0x1000 window) and id encoding ---- */
#define QCOM_IPCC_SEND            0x0cu
#define QCOM_IPCC_RECV_ID         0x10u
#define QCOM_IPCC_RECV_ENABLE     0x14u
#define QCOM_IPCC_RECV_DISABLE    0x18u
#define QCOM_IPCC_RECV_CLEAR      0x1cu
#define QCOM_IPCC_NONE            0xffffffffu

#define QCOM_IPCC_CLIENT_AOP      0u
#define QCOM_IPCC_CLIENT_LPASS    3u
#define QCOM_IPCC_SIGNAL_GLINK_QMP 0u
#define QCOM_IPCC_SIGNAL_SMP2P    2u

/* A doorbell id is the client in the high half and the signal in the low half. */
static inline UINT32 QcomIpccId(UINT32 client, UINT32 signal)
{
    return (client << 16) | (signal & 0xffffu);
}

#ifdef __cplusplus
}
#endif

#endif /* QCOM_SCM_H */
