/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* The two QCA6390 firmware blobs Phase B streams into the controller's RAM, as generated code.
 *
 * Nothing here is checked in. scripts/dagu/dagu-bluetooth.py reads the stock files from
 * package/Bluetooth/firmware/ at build time, verifies each one's SHA-256 against the digest
 * recorded in proprietary-files.txt, and writes build/dagu-bluetooth/DaguBtFirmwareBlob.cpp with
 * exactly the four objects below plus the "were the blobs there?" flag. A build with no blobs
 * produces the same symbols with `bytes = 0`, an empty sha string and `present = 0`, so the
 * archive still links and `bt.status` says `firmware=none` instead of the kernel build failing on
 * a machine that has never had the files.
 *
 * The blobs, as verified on the device (see package/Bluetooth/firmware/README.md):
 *
 *   htbtfw20.tlv  188628 bytes  sha256 37293f3583b9ebbbb6e7b5db7f3c8265bf732e4d56e10901a3ea5d93b6cb8968
 *   htnv20.bin      5733 bytes  sha256 7357f445b61276093820c8ec4a53e4988be286bbbc728b3e3527c5f146cfc182
 *
 * The digest strings are const so the probe can compare a freshly computed digest against the one
 * the build pinned; they are *not* a second copy of the data, and no code here parses a blob.
 *
 * Both arrays are `const`, so they land in __TEXT,__const. The generated TU has no static
 * constructor -- dagu-bluetooth.py keeps the same __DATA,__mod_init_func / __GLOBAL__sub_I_* gate
 * on it that it keeps on the probe -- because the archive is force-loaded into the kernel and an
 * initializer there would run before anything it touches exists.
 */
#ifndef DAGU_BT_FIRMWARE_H
#define DAGU_BT_FIRMWARE_H

#include "types.h"

/* The device-repository paths the build script reads. Kept here so a log line can name the file a
 * session is missing instead of only `firmware=none`. */
#define DAGU_BT_FIRMWARE_TLV_PATH "package/Bluetooth/firmware/htbtfw20.tlv"
#define DAGU_BT_FIRMWARE_NVM_PATH "package/Bluetooth/firmware/htnv20.bin"

/* htbtfw20.tlv: the ROM patch, a TLV blob whose byte 0 is 0x01 and whose download_mode is at
 * offset 14. `bytes` is 0 in a no-firmware build, in which case the array still exists (one 0
 * byte) so no caller ever dereferences a zero-length array. */
extern const UINT8 dagu_bt_tlv_firmware[];
extern const UINT32 dagu_bt_tlv_firmware_bytes;
extern const CHAR8 *const dagu_bt_tlv_firmware_sha;

/* htnv20.bin: the NVM tag list, byte 0 == 0x02, patched on a copy before download. */
extern const UINT8 dagu_bt_nvm_firmware[];
extern const UINT32 dagu_bt_nvm_firmware_bytes;
extern const CHAR8 *const dagu_bt_nvm_firmware_sha;

/* 1 only when the build found both files and their pinned digests matched. 0 in the stub, which is
 * the flag `bt.phaseb` turns into `outcome=no-firmware` before it touches the controller. */
extern const UINT32 dagu_bt_firmware_present;

#endif /* DAGU_BT_FIRMWARE_H */
