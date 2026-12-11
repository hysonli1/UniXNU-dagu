/* Compile-only stand-in for <skywalk/os_skywalk.h>, used ONLY by
 * package/Bluetooth/tests/run-host-tests.sh to type-check
 * package/Bluetooth/DaguBtSkywalk.cpp on a host with no XNU headers.
 *
 * Nothing links against it. It declares exactly the kernel-pipe surface the Skywalk half uses,
 * with the shapes `refs/other/SM8150_UniXNU-j716f-Denis0x00/package/wireless/J716fBtTransport.c`
 * calls them with: the controller/attribute/provider registration that builds a
 * `NEXUS_TYPE_KERNEL_PIPE` provider, the pbufpool the ring slots are allocated from, and the four
 * ring primitives `sync_tx`/`sync_rx` walk. A wrong arity or a wrong slot/packet spelling here is
 * a kernel build failure that this stub turns into a host failure first. */
#ifndef DAGU_BT_TEST_STUB_SKYWALK_OS_SKYWALK_H
#define DAGU_BT_TEST_STUB_SKYWALK_OS_SKYWALK_H

#include "types.h"

#include <sys/proc.h>  /* proc_t: the pre_connect argument */
#include <sys/types.h> /* errno_t / pid_t */
#include <uuid/uuid.h> /* uuid_t: 16 bytes, counted nowhere else in the stub set */

typedef struct stub_nexus_controller *nexus_controller_t;
typedef struct stub_nexus *kern_nexus_t;
typedef struct stub_nexus_provider *kern_nexus_provider_t;
typedef struct stub_nexus_attr *nexus_attr_t;
typedef struct stub_channel *kern_channel_t;
typedef struct stub_channel_ring *kern_channel_ring_t;
typedef struct stub_channel_slot *kern_channel_slot_t;
typedef struct stub_pbufpool *kern_pbufpool_t;
typedef struct stub_packet *kern_packet_t;
typedef struct stub_buflet *kern_buflet_t;
/* XNU spells this `boolean_t`; the host has no such name, and the ring init callback's flag is
 * the only place it appears. */
#ifndef DAGU_BT_TEST_STUB_BOOLEAN_T
#define DAGU_BT_TEST_STUB_BOOLEAN_T
typedef int boolean_t;
#endif

typedef UINT32 nexus_port_t;

#define NEXUS_TYPE_KERNEL_PIPE 3

#define NEXUS_ATTR_SLOT_BUF_SIZE 1
#define NEXUS_ATTR_TX_SLOTS      2
#define NEXUS_ATTR_RX_SLOTS      3

#define KERN_NEXUS_DOMAIN_PROVIDER_CURRENT_VERSION 1u
#define KERN_NEXUS_CURRENT_VERSION                 1u
#define KERN_PBUFPOOL_CURRENT_VERSION              1u

#define NXPIF_VIRTUAL_DEVICE 0x1u
#define KBIF_VIRTUAL_DEVICE  0x1u
#define KBIF_QUANTUM         0x2u

#define NEXUS_PORT_KERNEL_PIPE_CLIENT 0u
#define NEXUS_BIND_PID                1u

struct kern_nexus_provider_init {
    UINT32 nxpi_version;
    UINT32 nxpi_flags;
    errno_t (*nxpi_pre_connect)(kern_nexus_provider_t, proc_t, kern_nexus_t, nexus_port_t,
                                kern_channel_t, void **);
    errno_t (*nxpi_connected)(kern_nexus_provider_t, kern_nexus_t, kern_channel_t);
    void (*nxpi_pre_disconnect)(kern_nexus_provider_t, kern_nexus_t, kern_channel_t);
    void (*nxpi_disconnected)(kern_nexus_provider_t, kern_nexus_t, kern_channel_t);
    errno_t (*nxpi_ring_init)(kern_nexus_provider_t, kern_nexus_t, kern_channel_t,
                              kern_channel_ring_t, boolean_t, void **);
    void (*nxpi_ring_fini)(kern_nexus_provider_t, kern_nexus_t, kern_channel_ring_t);
    errno_t (*nxpi_sync_tx)(kern_nexus_provider_t, kern_nexus_t, kern_channel_ring_t, UINT32);
    errno_t (*nxpi_sync_rx)(kern_nexus_provider_t, kern_nexus_t, kern_channel_ring_t, UINT32);
};

struct kern_pbufpool_init {
    UINT32 kbi_version;
    UINT32 kbi_flags;
    UINT32 kbi_packets;
    UINT32 kbi_bufsize;
    UINT32 kbi_max_frags;
    UINT8  kbi_name[64];
};

struct kern_nexus_init {
    UINT32 nxi_version;
    kern_pbufpool_t nxi_tx_pbufpool;
};

extern "C" {
errno_t kern_nexus_controller_create(nexus_controller_t *out);
errno_t kern_nexus_get_default_domain_provider(UINT32 type, uuid_t *provider);
errno_t kern_nexus_controller_destroy(nexus_controller_t controller);
errno_t kern_nexus_attr_create(nexus_attr_t *out);
errno_t kern_nexus_attr_set(nexus_attr_t attr, UINT32 name, UINT64 value);
void kern_nexus_attr_destroy(nexus_attr_t attr);
errno_t kern_nexus_controller_register_provider(nexus_controller_t controller, uuid_t domain,
                                                const UINT8 *name, void *init, UINTN initSize,
                                                nexus_attr_t attr, uuid_t *provider);
errno_t kern_nexus_controller_deregister_provider(nexus_controller_t controller, uuid_t provider);
errno_t kern_nexus_controller_alloc_provider_instance(nexus_controller_t controller,
                                                      uuid_t provider, void *providerCtx,
                                                      void *channelCtx, uuid_t *instance,
                                                      struct kern_nexus_init *init);
errno_t kern_nexus_controller_free_provider_instance(nexus_controller_t controller,
                                                      uuid_t instance);
errno_t kern_nexus_controller_bind_provider_instance(nexus_controller_t controller,
                                                      uuid_t instance, nexus_port_t *port,
                                                      pid_t pid, void *key, void *ctx, UINT32 flags,
                                                      UINT32 bindFlags);
errno_t kern_nexus_get_pbufpool(kern_nexus_t nexus, void *flags, kern_pbufpool_t *pool);

errno_t kern_pbufpool_create(struct kern_pbufpool_init *init, kern_pbufpool_t *pool, void *arg);
errno_t kern_pbufpool_destroy(kern_pbufpool_t pool);
errno_t kern_pbufpool_alloc_nosleep(kern_pbufpool_t pool, UINT32 packets, kern_packet_t *packet);
void kern_pbufpool_free(kern_pbufpool_t pool, kern_packet_t packet);

errno_t kern_channel_notify(kern_channel_ring_t ring, UINT32 flags);
kern_channel_slot_t kern_channel_get_next_slot(kern_channel_ring_t ring,
                                                kern_channel_slot_t slot, void *slotInfo);
void kern_channel_advance_slot(kern_channel_ring_t ring, kern_channel_slot_t slot);
errno_t kern_channel_reclaim(kern_channel_ring_t ring);
kern_packet_t kern_channel_slot_get_packet(kern_channel_ring_t ring, kern_channel_slot_t slot);
errno_t kern_channel_slot_attach_packet(kern_channel_ring_t ring, kern_channel_slot_t slot,
                                        kern_packet_t packet);

kern_buflet_t kern_packet_get_next_buflet(kern_packet_t packet, kern_buflet_t buflet);
UINT32 kern_packet_get_data_length(kern_packet_t packet);
void *kern_packet_get_data_address(kern_packet_t packet);
errno_t kern_packet_finalize(kern_packet_t packet);
void kern_packet_clear_flow_uuid(kern_packet_t packet);

UINT32 kern_buflet_get_data_offset(kern_buflet_t buflet);
UINT32 kern_buflet_get_data_limit(kern_buflet_t buflet);
void *kern_buflet_get_data_address(kern_buflet_t buflet);
errno_t kern_buflet_set_data_offset(kern_buflet_t buflet, UINT32 offset);
errno_t kern_buflet_set_data_length(kern_buflet_t buflet, UINT32 length);
}

#endif /* DAGU_BT_TEST_STUB_SKYWALK_OS_SKYWALK_H */
