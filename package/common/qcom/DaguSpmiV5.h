/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Transitional include path only. The SPMI PMIC arbiter v5 interface moved to
 * package/qcom/spmi/DaguSpmiV5.h, which is now the one canonical copy: the window layout,
 * the command encoding, the byte read/write path, the multi-byte and stable reads, and the
 * shared bus every PMIC consumer in this tree runs through. DaguSpmiV5.cpp lives beside it.
 *
 * This file stays so that a caller -- or a build script's include list -- that still says
 * "qcom/DaguSpmiV5.h" resolves to that same copy instead of to a stale duplicate. It is a
 * forwarder and nothing else: do not add anything here, because anything added here is a
 * second copy of an arbiter fact that can drift from the real one, which is the exact bug
 * this move removed.
 *
 * The guard is deliberately NOT DAGU_SPMI_V5_H: the canonical header defines that one, and
 * reusing it here would make the canonical include a no-op when a translation unit reaches
 * this file first. */
#ifndef DAGU_SPMI_V5_FORWARD_H
#define DAGU_SPMI_V5_FORWARD_H

#include "../../qcom/spmi/DaguSpmiV5.h"

#endif /* DAGU_SPMI_V5_FORWARD_H */
