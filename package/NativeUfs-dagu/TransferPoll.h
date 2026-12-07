// SPDX-License-Identifier: BSD-2-Clause-Patent
// Single-slot completion policy. Port supplies ordered MMIO, invalidate-only
// descriptor reads, a monotonic deadline and bounded pacing. No resubmission.
#include "types.h"
enum class UfsTransferEnd { Completed, Fatal, Timeout };
struct UfsTransferPoll {
  UINT32 polls = 0, doorbellSeen = 0, interruptSeen = 0, ocs = 15;
};
static constexpr UINT32 kUfsFatalStatus = 0x71880U;

template <class Port>
static UfsTransferEnd pollUfsTransfer(Port &port, UfsTransferPoll &state)
{
  for (;;) {
    ++state.polls;
    UINT32 doorbell = port.doorbell();
    state.doorbellSeen |= doorbell;
    state.interruptSeen |= port.interrupt();
    if (state.interruptSeen & kUfsFatalStatus) return UfsTransferEnd::Fatal;
    if (!(doorbell & 1)) {
      state.ocs = port.completedOcs();
      // A zero doorbell alone does not prove that this command was accepted.
      // Also allow a completion so fast that software never observes DB=1.
      if (state.ocs != 15) return UfsTransferEnd::Completed;
    }
    if (port.expired()) {
      // Re-check once after expiry: preemption between doorbell() and expired()
      // can leave a stale doorbell=1 even though the controller already completed.
      UINT32 finalDb = port.doorbell();
      state.doorbellSeen |= finalDb;
      state.interruptSeen |= port.interrupt();
      if (state.interruptSeen & kUfsFatalStatus) return UfsTransferEnd::Fatal;
      if (!(finalDb & 1)) {
        state.ocs = port.completedOcs();
        if (state.ocs != 15) return UfsTransferEnd::Completed;
      }
      return UfsTransferEnd::Timeout;
    }
    port.delay();
  }
}
