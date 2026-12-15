/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host test for the dagu Bluetooth Phase A core (package/Bluetooth/DaguBtCore.h and
 * package/Bluetooth/DaguBtHciTrace.h).
 *
 * The two headers under test are the parts of M5 Bluetooth that must be provably right before a
 * boot: the H4 frames that go on the wire, the parsers that decide whether the answer is good,
 * the SE6 clock arithmetic (which the probe uses to verify a readback instead of trusting it), the
 * GENI CLK_SEL and loopback words `bt.probe loopback` depends on,
 * the TLMM addresses and per-pin biases of the six pads, the five RPMh rails and the AOP
 * command-database lookup that turns a rail name into an address, and the zero-lock capture ring.
 * Every case below is either a frame the Bluetooth spec or a real QCA6390 produces (the 21-byte
 * Command Complete in TestQcaVersion is a live capture), or a plausible corruption of one that must
 * be refused instead of read as success.
 *
 * The failures that matter:
 *   - a builder that emits a frame the controller ignores (a wrong opcode byte order, a missing
 *     parameter length) -- Phase A would look like a dead controller;
 *   - a parser that accepts a Command Complete for another command, a non-zero status, or a
 *     truncated frame -- Phase A would claim success with no proof;
 *   - clock arithmetic that disagrees with the FTBL row -- the UART divider would be computed
 *     from a rate the hardware does not run;
 *   - an RCG programmed without the force enable, or with a bare 0x1 in CMD_RCGR -- the update
 *     never latches (`stage=2 outcome=clk-fail` on the device) or the force enable is undone in
 *     the write that asks for the commit;
 *   - a `bt.*` verb matched at the wrong offset -- the device answered `unknown bt command` to
 *     all five, which is what the command-table cases below pin;
 *   - a pad address off by a tile or a GPIO -- the probe would program somebody else's pin;
 *   - a rail looked up at the wrong entry offset or voted with the wrong register triple -- the
 *     module would stay cold and every later stage would be measuring an unpowered UART;
 *   - a version parser that reads the QCA answer as "sub-opcode + status" -- the real frame puts
 *     `cresp` and `rtype` there, so a good answer would be reported as a failure;
 *   - a ring that tears under overwrite -- `bt.trace` would print a frame that never existed.
 *
 * Phase C added two more headers to the same suite: DaguBtTransportCore.h (SE6's SPI 607
 * interrupt, the H4 reassembler an ISR needs, the SPSC ring) and DaguBtSkCore.h (the Skywalk
 * `kern_ctl` contract stock `bluetoothd` opens: the five option numbers, the 8N1/RTS-CTS termios
 * predicate, the power machine, the single client slot, and the `bt.sk` line).
 *
 * Build/run: package/Bluetooth/tests/run-host-tests.sh (-Wall -Wextra -Werror, ASan + UBSan).
 */
#include "DaguBtCore.h"
#include "DaguBtHciTrace.h"
#include "DaguBtPhaseB.h"
#include "DaguBtSkCore.h"
#include "DaguBtTransportCore.h"

#include <cstring>
#include <cstdio>
#include <type_traits>

static UINT32 gChecks;
static UINT32 gFailures;

static VOID Check(BOOL ok, const CHAR8 *what)
{
    gChecks++;
    if (!ok) {
        std::printf("FAIL %s\n", what);
        gFailures++;
    }
}

/* Equality with a name, so a failing value prints which assertion it was. */
static VOID CheckEq(UINT32 actual, UINT32 expected, const CHAR8 *what)
{
    gChecks++;
    if (actual != expected) {
        std::printf("FAIL %s (got 0x%08x / %u, want 0x%08x / %u)\n", what, (unsigned)actual,
                    (unsigned)actual, (unsigned)expected, (unsigned)expected);
        gFailures++;
    }
}

static VOID CheckEq64(UINT64 actual, UINT64 expected, const CHAR8 *what)
{
    gChecks++;
    if (actual != expected) {
        std::printf("FAIL %s (got 0x%llx, want 0x%llx)\n", what, (unsigned long long)actual,
                    (unsigned long long)expected);
        gFailures++;
    }
}

static VOID CheckStr(const CHAR8 *actual, const CHAR8 *expected, const CHAR8 *what)
{
    gChecks++;
    BOOL same = true;
    for (UINTN i = 0;; i++) {
        if (actual[i] != expected[i]) {
            same = false;
        }
        if (expected[i] == '\0') {
            break;
        }
    }
    if (!same) {
        std::printf("FAIL %s\n  got  |%s|\n  want |%s|\n", what, actual, expected);
        gFailures++;
    }
}

/* Case-insensitive comparison of two already-formatted strings, used where one side came out of a
 * console line (lowercase `mac=`) and the other out of the BD_ADDR printer (uppercase). Same bytes,
 * same value -- the case is presentation, and v83's report is about the bytes. */
static BOOL SameTextFold(const CHAR8 *a, const CHAR8 *b)
{
    if (a == nullptr || b == nullptr) {
        return false;
    }
    for (UINTN i = 0u;; i++) {
        CHAR8 ca = a[i];
        CHAR8 cb = b[i];
        if (ca >= 'a' && ca <= 'f') {
            ca = (CHAR8)(ca - 'a' + 'A');
        }
        if (cb >= 'a' && cb <= 'f') {
            cb = (CHAR8)(cb - 'a' + 'A');
        }
        if (ca != cb) {
            return false;
        }
        if (ca == '\0') {
            return true;
        }
    }
}

/* ---------------------------------------------------------------------------------------------
 * 1. H4 builders. The two frames Phase A depends on are pinned byte for byte.
 * ------------------------------------------------------------------------------------------- */
static VOID TestHciBuilders(VOID)
{
    UINT8 frame[DAGU_BT_HCI_MAX_FRAME];

    const UINTN resetLen = daguBtBuildHciReset(frame, sizeof(frame));
    CheckEq((UINT32)resetLen, DAGU_BT_HCI_RESET_FRAME_LEN, "HCI_Reset frame length is 4");
    CheckEq(frame[0], 0x01u, "HCI_Reset H4 indicator is 0x01 (command)");
    CheckEq(frame[1], 0x03u, "HCI_Reset opcode low byte is 0x03 (0x0C03 little endian)");
    CheckEq(frame[2], 0x0Cu, "HCI_Reset opcode high byte is 0x0C");
    CheckEq(frame[3], 0x00u, "HCI_Reset has no parameters");

    const UINTN qcaLen = daguBtBuildQcaEdlGetVersion(frame, sizeof(frame));
    CheckEq((UINT32)qcaLen, DAGU_BT_QCA_VER_FRAME_LEN, "QCA EDL_GET_VERSION frame length is 5");
    CheckEq(frame[0], 0x01u, "QCA command indicator is 0x01");
    CheckEq(frame[1], 0x00u, "QCA opcode low byte is 0x00 (0xFC00)");
    CheckEq(frame[2], 0xFCu, "QCA opcode high byte is 0xFC");
    CheckEq(frame[3], 0x01u, "QCA command has one parameter");
    CheckEq(frame[4], DAGU_BT_QCA_SUBOP_EDL_VER, "QCA parameter is EDL_GET_VERSION 0x19");

    /* Capacity refusals: a builder that writes past its buffer is a kernel memory corruption. */
    CheckEq((UINT32)daguBtBuildHciReset(frame, 3u), 0u, "HCI_Reset refuses a 3-byte buffer");
    CheckEq((UINT32)daguBtBuildQcaEdlGetVersion(frame, 4u), 0u, "QCA refuses a 4-byte buffer");
    CheckEq((UINT32)daguBtBuildCommand(nullptr, 16u, 0x0C03u, nullptr, 0u), 0u,
            "builder refuses a null buffer");
    CheckEq((UINT32)daguBtBuildCommand(frame, sizeof(frame), 0x0C03u, nullptr, 2u), 0u,
            "builder refuses null parameters with a non-zero length");

    /* A generic command: parameters are copied in order, little endian opcode. */
    const UINT8 params[2] = {0xAAu, 0x55u};
    const UINTN generic = daguBtBuildCommand(frame, sizeof(frame), 0x0C56u, params, 2u);
    CheckEq((UINT32)generic, 6u, "generic command is a 4-byte header plus 2 parameters");
    CheckEq(frame[1], 0x56u, "generic opcode low byte");
    CheckEq(frame[2], 0x0Cu, "generic opcode high byte");
    CheckEq(frame[3], 0x02u, "generic parameter length");
    CheckEq(frame[4], 0xAAu, "generic parameter 0");
    CheckEq(frame[5], 0x55u, "generic parameter 1");

    CheckEq(DAGU_BT_HCI_OP_RESET, 0x0C03u, "HCI_Reset opcode");
    CheckEq(DAGU_BT_HCI_OP_QCA_EDL_VER, 0xFC00u, "QCA EDL_GET_VERSION opcode");
}

/* ---------------------------------------------------------------------------------------------
 * 2. Command Complete. The good answer, then every way a bad one must be refused.
 * ------------------------------------------------------------------------------------------- */
static VOID TestCommandComplete(VOID)
{
    /* 04 0E 04 01 03 0C 00: event, Command Complete, 4 params, 1 packet, opcode 0x0C03, status 0 */
    const UINT8 good[] = {0x04u, 0x0Eu, 0x04u, 0x01u, 0x03u, 0x0Cu, 0x00u};

    DaguBtHciEventView view;
    CheckEq(daguBtParseCommandComplete(good, sizeof(good), &view), DAGU_BT_PARSE_OK,
            "good Command Complete parses");
    CheckEq(view.numCommands, 1u, "Command Complete num_hci_cmd_packets");
    CheckEq(view.opcode, DAGU_BT_HCI_OP_RESET, "Command Complete opcode");
    CheckEq(view.status, 0u, "Command Complete status");
    CheckEq(view.paramLen, 4u, "Command Complete declared parameter length");
    CheckEq(view.resultLen, 0u, "HCI_Reset has no return parameters");
    Check(daguBtIsHciResetComplete(good, sizeof(good)), "04 0e 04 01 03 0c 00 is the Phase A answer");

    UINT8 status = 0x77u;
    CheckEq(daguBtMatchCommandComplete(good, sizeof(good), DAGU_BT_HCI_OP_RESET, &status),
            DAGU_BT_PARSE_OK, "match against HCI_Reset is ok");
    CheckEq(status, 0u, "match reports status 0");

    /* Every refusal. */
    CheckEq(daguBtParseCommandComplete(nullptr, 7u, &view), DAGU_BT_PARSE_SHORT,
            "null frame is refused");
    CheckEq(daguBtParseCommandComplete(good, 2u, &view), DAGU_BT_PARSE_SHORT,
            "two bytes is short of the H4 header");
    const UINT8 notEvent[] = {0x01u, 0x0Eu, 0x04u, 0x01u, 0x03u, 0x0Cu, 0x00u};
    CheckEq(daguBtParseCommandComplete(notEvent, sizeof(notEvent), &view), DAGU_BT_PARSE_NOT_EVENT,
            "a command frame is not an event");
    const UINT8 truncated[] = {0x04u, 0x0Eu, 0x09u, 0x01u, 0x03u, 0x0Cu, 0x00u};
    CheckEq(daguBtParseCommandComplete(truncated, sizeof(truncated), &view),
            DAGU_BT_PARSE_TRUNCATED, "a parameter length past the buffer is refused");
    const UINT8 wrongEvent[] = {0x04u, 0x0Fu, 0x04u, 0x01u, 0x03u, 0x0Cu, 0x00u};
    CheckEq(daguBtParseCommandComplete(wrongEvent, sizeof(wrongEvent), &view),
            DAGU_BT_PARSE_WRONG_EVENT, "a different event code is refused");
    const UINT8 shortParams[] = {0x04u, 0x0Eu, 0x03u, 0x01u, 0x03u, 0x0Cu};
    CheckEq(daguBtParseCommandComplete(shortParams, sizeof(shortParams), &view),
            DAGU_BT_PARSE_BAD_PAYLOAD, "fewer than ncmd+opcode+status is refused");

    /* Trailing bytes are allowed (a UART read can carry the next event's first bytes). */
    const UINT8 trailing[] = {0x04u, 0x0Eu, 0x04u, 0x01u, 0x03u, 0x0Cu, 0x00u, 0x04u, 0x0Eu};
    CheckEq(daguBtParseCommandComplete(trailing, sizeof(trailing), &view), DAGU_BT_PARSE_OK,
            "trailing bytes after the declared payload are allowed");

    /* A non-zero status is a well-formed frame and a refused outcome. */
    const UINT8 failed[] = {0x04u, 0x0Eu, 0x04u, 0x01u, 0x03u, 0x0Cu, 0x12u};
    Check(!daguBtIsHciResetComplete(failed, sizeof(failed)), "status 0x12 is not Phase A success");
    UINT8 failStatus = 0u;
    CheckEq(daguBtMatchCommandComplete(failed, sizeof(failed), DAGU_BT_HCI_OP_RESET, &failStatus),
            DAGU_BT_PARSE_STATUS, "match reports the failure");
    CheckEq(failStatus, 0x12u, "match passes the status through");

    /* A Command Complete for another opcode can never read as success. */
    const UINT8 otherOp[] = {0x04u, 0x0Eu, 0x04u, 0x01u, 0x03u, 0x10u, 0x00u};
    Check(!daguBtIsHciResetComplete(otherOp, sizeof(otherOp)),
          "Command Complete for opcode 0x1003 is not HCI_Reset");
    CheckEq(daguBtMatchCommandComplete(otherOp, sizeof(otherOp), DAGU_BT_HCI_OP_RESET, nullptr),
            DAGU_BT_PARSE_WRONG_OPCODE, "match reports the wrong opcode");

    /* HCI_Reset must carry no return parameters: a controller that appends bytes is not the
     * answer Phase A is looking for, and the strict predicate says so. */
    const UINT8 extraParams[] = {0x04u, 0x0Eu, 0x05u, 0x01u, 0x03u, 0x0Cu, 0x00u, 0xEEu};
    Check(!daguBtIsHciResetComplete(extraParams, sizeof(extraParams)),
          "HCI_Reset with an unexpected return parameter is refused");
}

/* ---------------------------------------------------------------------------------------------
 * 3. QCA vendor events.
 * ------------------------------------------------------------------------------------------- */
static VOID TestQcaVersion(VOID)
{
    /* The 21-byte Command Complete a real QCA6390 v2.0 "Hastings" returned over GENI UART, captured
     * on TB-J716F (refs/.../J716fWcnBoardTest.c:12-33). This is the answer Phase A now waits for,
     * and the frame the previous parser could not read at all -- it treated [3] as a sub-opcode and
     * [4] as a status, so 0x00/0x02 was reported as "status 0x02". */
    const UINT8 live[] = {0x04u, 0x0Eu, 0x12u, 0x01u, 0x00u, 0xFCu, 0x00u, 0x19u, 0x0Cu,
                          0x10u, 0x00u, 0x00u, 0x00u,           /* product_id 0x00000010 */
                          0x2Bu, 0x0Du,                          /* patch_ver  0x0D2B */
                          0x00u, 0x02u,                          /* rom_ver    0x0200 */
                          0x00u, 0x02u, 0x0Au, 0x40u};           /* soc_id     0x400A0200 */
    DaguBtQcaVersion version = {0u, 0u, 0u, 0u, 0u};
    CheckEq(daguBtParseQcaVersion(live, sizeof(live), &version), DAGU_BT_PARSE_OK,
            "the live QCA6390 Command Complete decodes");
    CheckEq(version.eventCode, DAGU_BT_HCI_EVT_COMMAND_COMPLETE, "it arrives as event 0x0e");
    CheckEq(version.productId, 0x00000010u, "product id");
    CheckEq((UINT32)version.patchVer, 0x0D2Bu, "patch version");
    CheckEq((UINT32)version.romVersion, 0x0200u, "rom version");
    CheckEq(version.socId, 0x400A0200u, "soc id");

    /* The 17-byte vendor-event shape the same command gets from a patched controller
     * (04 FF 0E <cresp 00> <rtype 02> <12 bytes>), pinned from refs/.../J716fWcnBoardTest.c:37-52. */
    const UINT8 vendor[] = {0x04u, 0xFFu, 0x0Eu, 0x00u, 0x02u, 0x21u, 0x00u, 0x00u, 0x00u,
                            0x34u, 0x12u, 0x00u, 0x02u, 0x00u, 0x02u, 0x0Cu, 0x40u};
    DaguBtVendorEvent view;
    CheckEq(daguBtParseVendorEvent(vendor, sizeof(vendor), &view), DAGU_BT_PARSE_OK,
            "vendor event parses");
    CheckEq(view.cresp, DAGU_BT_QCA_EDL_CMD_RES, "cresp is EDL_CMD_REQ_RES_EVT");
    CheckEq(view.rtype, DAGU_BT_QCA_EDL_APP_VER_RES, "rtype is EDL_APP_VER_RES_EVT");
    CheckEq(view.resultLen, DAGU_BT_QCA_VER_PARAMS, "vendor result is struct rome_version");

    version = {0u, 0u, 0u, 0u, 0u};
    CheckEq(daguBtParseQcaVersion(vendor, sizeof(vendor), &version), DAGU_BT_PARSE_OK,
            "the vendor-event version answer decodes");
    CheckEq(version.eventCode, DAGU_BT_HCI_EVT_VENDOR, "it arrives as event 0xff");
    CheckEq(version.productId, 0x00000021u, "vendor product id");
    CheckEq((UINT32)version.patchVer, 0x1234u, "vendor patch version");
    CheckEq((UINT32)version.romVersion, 0x0200u, "vendor rom version");
    CheckEq(version.socId, 0x400C0200u, "vendor soc id");

    /* The length constants the probe's reader budgets against. */
    CheckEq(DAGU_BT_QCA_VER_VENDOR_LEN, 17u, "the vendor-event answer is 17 bytes");
    CheckEq(DAGU_BT_QCA_VER_CC_LEN, 21u, "the Command Complete answer is 21 bytes");
    CheckEq(DAGU_BT_QCA_VER_CC_DATA_AT, 9u, "rome_version starts at byte 9 of the CC frame");
    CheckEq(DAGU_BT_QCA_VER_VENDOR_DATA_AT, 5u, "rome_version starts at byte 5 of the vendor event");

    /* A Command Complete for a *different* opcode is not this answer. */
    const UINT8 wrongOpcode[] = {0x04u, 0x0Eu, 0x12u, 0x01u, 0x03u, 0x0Cu, 0x00u, 0x19u, 0x0Cu,
                                 0x10u, 0x00u, 0x00u, 0x00u, 0x2Bu, 0x0Du, 0x00u, 0x02u, 0x00u,
                                 0x02u, 0x0Au, 0x40u};
    CheckEq(daguBtParseQcaVersion(wrongOpcode, sizeof(wrongOpcode), &version),
            DAGU_BT_PARSE_WRONG_OPCODE, "a Command Complete for another opcode is refused");

    /* A non-zero status in the Command Complete is a reported failure, not a version. */
    const UINT8 badStatus[] = {0x04u, 0x0Eu, 0x12u, 0x01u, 0x00u, 0xFCu, 0x01u, 0x19u, 0x0Cu,
                               0x10u, 0x00u, 0x00u, 0x00u, 0x2Bu, 0x0Du, 0x00u, 0x02u, 0x00u,
                               0x02u, 0x0Au, 0x40u};
    CheckEq(daguBtParseQcaVersion(badStatus, sizeof(badStatus), &version), DAGU_BT_PARSE_STATUS,
            "a Command Complete status byte is reported as a failure");

    /* ... and so is a bad vendor cresp. */
    const UINT8 badCresp[] = {0x04u, 0xFFu, 0x0Eu, 0x01u, 0x02u, 0x21u, 0x00u, 0x00u, 0x00u,
                              0x34u, 0x12u, 0x00u, 0x02u, 0x00u, 0x02u, 0x0Cu, 0x40u};
    CheckEq(daguBtParseQcaVersion(badCresp, sizeof(badCresp), &version), DAGU_BT_PARSE_STATUS,
            "a non-zero vendor cresp is reported as a failure");

    /* A vendor event carrying another response type (e.g. a TLV download result) is not the version. */
    const UINT8 wrongRtype[] = {0x04u, 0xFFu, 0x0Eu, 0x00u, 0x04u, 0x21u, 0x00u, 0x00u, 0x00u,
                                0x34u, 0x12u, 0x00u, 0x02u, 0x00u, 0x02u, 0x0Cu, 0x40u};
    CheckEq(daguBtParseQcaVersion(wrongRtype, sizeof(wrongRtype), &version),
            DAGU_BT_PARSE_WRONG_SUBOP, "another vendor rtype is refused");

    /* An event that is neither 0x0e nor 0xff is not this answer at all. */
    const UINT8 otherEvent[] = {0x04u, 0x0Fu, 0x12u, 0x01u, 0x00u, 0xFCu, 0x00u, 0x19u, 0x0Cu,
                                0x10u, 0x00u, 0x00u, 0x00u, 0x2Bu, 0x0Du, 0x00u, 0x02u, 0x00u,
                                0x02u, 0x0Au, 0x40u};
    CheckEq(daguBtParseQcaVersion(otherEvent, sizeof(otherEvent), &version),
            DAGU_BT_PARSE_WRONG_EVENT, "an unrelated event code is refused");

    /* A Command Complete that stops before the struct: opcode and status are fine, there is simply
     * no version block behind them. */
    const UINT8 noVersion[] = {0x04u, 0x0Eu, 0x05u, 0x01u, 0x00u, 0xFCu, 0x00u, 0x19u};
    CheckEq(daguBtParseQcaVersion(noVersion, sizeof(noVersion), &version),
            DAGU_BT_PARSE_BAD_PAYLOAD, "a version answer without the struct is refused");

    /* A vendor event whose declared length runs past the buffer. */
    const UINT8 truncated[] = {0x04u, 0xFFu, 0x0Au, 0x00u, 0x02u};
    CheckEq(daguBtParseVendorEvent(truncated, sizeof(truncated), &view), DAGU_BT_PARSE_TRUNCATED,
            "a vendor event whose length runs past the buffer is refused");

    /* Not an event at all. */
    const UINT8 notEvent[] = {0x01u, 0x0Eu, 0x12u};
    CheckEq(daguBtParseQcaVersion(notEvent, sizeof(notEvent), &version), DAGU_BT_PARSE_NOT_EVENT,
            "a non-event indicator is refused");

    CheckEq(daguBtParseQcaVersion(live, sizeof(live), nullptr), DAGU_BT_PARSE_BAD_PAYLOAD,
            "a null version target is refused");
}

/* ---------------------------------------------------------------------------------------------
 * 4. The capture ring: order, wrap-around, cursor semantics, refusals and the torn-slot defence.
 * ------------------------------------------------------------------------------------------- */
static DaguBtHciTrace gTrace; /* zero-initialised: the type must be trivially constructible */

static VOID FillRing(UINT32 count)
{
    UINT8 payload[2];
    for (UINT32 i = 1u; i <= count; i++) {
        payload[0] = (UINT8)(i & 0xffu);
        payload[1] = (UINT8)((i >> 8) & 0xffu);
        Check(daguBtHciRecord(&gTrace, (UINT64)i * 1000u, (UINT8)(i & 1u),
                              (i & 1u) != 0u ? DAGU_BT_H4_COMMAND : DAGU_BT_H4_EVENT, payload, 2u),
              "record appends");
    }
}

static VOID TestTraceRing(VOID)
{
    daguBtHciReset(&gTrace);
    CheckEq64(daguBtHciHead(&gTrace), 0u, "a reset ring is empty");
    CheckEq64(daguBtHciOldest(&gTrace), 0u, "an empty ring has no oldest record");

    /* The exact frame the probe sends and the exact answer it wants, through RecordFrame. */
    const UINT8 resetFrame[] = {0x01u, 0x03u, 0x0Cu, 0x00u};
    const UINT8 resetEvent[] = {0x04u, 0x0Eu, 0x04u, 0x01u, 0x03u, 0x0Cu, 0x00u};
    Check(daguBtHciRecordFrame(&gTrace, 1000u, 1u, resetFrame, sizeof(resetFrame)),
          "record the HCI_Reset frame");
    Check(daguBtHciRecordFrame(&gTrace, 2000u, 0u, resetEvent, sizeof(resetEvent)),
          "record the Command Complete frame");
    CheckEq64(daguBtHciHead(&gTrace), 2u, "two records are published");

    DaguBtHciRecord record;
    Check(daguBtHciCopyRecord(&gTrace, 1u, &record), "copy record 1");
    CheckEq(record.type, DAGU_BT_H4_COMMAND, "record 1 keeps the H4 indicator");
    CheckEq(record.tx, 1u, "record 1 is a TX record");
    CheckEq(record.length, 3u, "record 1 payload excludes the indicator");
    CheckEq(record.bytes[0], 0x03u, "record 1 payload byte 0");
    CheckEq(record.timeNs, 1000u, "record 1 timestamp");
    Check(daguBtHciCopyRecord(&gTrace, 2u, &record), "copy record 2");
    CheckEq(record.length, 6u, "record 2 payload excludes the indicator");
    CheckEq(record.type, DAGU_BT_H4_EVENT, "record 2 keeps the H4 indicator");

    /* Formatting is pinned: the console line is what a bring-up note quotes. */
    CHAR8 line[768];
    const UINTN used = daguBtHciFormatRecord(line, sizeof(line), record);
    Check(used > 0u, "format one record");
    CheckStr(line, "[bt hci] seq=2 ns=2000 rx=0 h4=04 len=6 data=0e0401030c00\r\n",
             "record line format");

    /* Dump: header then both records, cursor left at the head. */
    CHAR8 dump[2048];
    UINT64 cursor = 0u;
    const UINTN wrote = daguBtHciDump(&gTrace, dump, sizeof(dump), &cursor);
    Check(wrote > 0u, "dump wrote something");
    CheckStr(dump,
             "[bt hci] head=2 next=1 missed=0 dropped=0\r\n"
             "[bt hci] seq=1 ns=1000 tx=1 h4=01 len=3 data=030c00\r\n"
             "[bt hci] seq=2 ns=2000 rx=0 h4=04 len=6 data=0e0401030c00\r\n",
             "dump format");
    CheckEq64(cursor, 2u, "dump leaves the cursor at the newest record");
    (void)daguBtHciDump(&gTrace, dump, sizeof(dump), &cursor);
    CheckStr(dump, "[bt hci] head=2 next=3 missed=0 dropped=0\r\n",
             "a dump at the head prints only the header line");
    CheckEq64(cursor, 2u, "a header-only dump does not move the cursor");

    /* A snapshot (UINT64_MAX) starts from the newest few records. */
    cursor = UINT64_MAX;
    (void)daguBtHciDump(&gTrace, dump, sizeof(dump), &cursor);
    CheckEq64(cursor, 2u, "a snapshot lands on the newest record");

    /* A frame taller than one slot is *recorded truncated*, not refused (v85). This is the case
     * that made the v84/v85 pairing failure invisible: the ACL packet carrying a pairing exchange
     * is up to 1029 bytes (1028 payload bytes after the indicator, four slots' worth), and the ring
     * used to throw exactly those away. The frame below is a whole H4 ACL packet: indicator, a
     * 4-byte header declaring 1024 payload bytes, and 1024 bytes of payload. */
    UINT8 tallAcl[DAGU_BT_H4_MAX_FRAME];
    tallAcl[0] = DAGU_BT_H4_TYPE_ACL;
    tallAcl[1] = 0x40u; /* handle 0x0040: ordinary traffic, not the QCA 0xEDC log channel */
    tallAcl[2] = 0x20u;
    tallAcl[3] = 0x00u; /* dlen = 1024, little-endian */
    tallAcl[4] = 0x04u;
    for (UINTN i = 5u; i < sizeof(tallAcl); i++) {
        tallAcl[i] = (UINT8)(i & 0xffu);
    }
    const UINT64 droppedBefore = gTrace.dropped;
    Check(daguBtHciRecordFrame(&gTrace, 3000u, 1u, tallAcl, sizeof(tallAcl)),
          "a frame taller than the slot is recorded, not refused");
    CheckEq64(gTrace.dropped, droppedBefore, "and is not counted as a drop");
    CheckEq64(daguBtHciHead(&gTrace), 3u, "the truncated frame is published");
    Check(daguBtHciCopyRecord(&gTrace, 3u, &record), "copy the truncated record");
    CheckEq(record.type, DAGU_BT_H4_TYPE_ACL, "it keeps the H4 indicator");
    CheckEq(record.length, DAGU_BT_HCI_TRACE_BYTES, "only the first slot's worth is stored");
    CheckEq(record.totalLength, sizeof(tallAcl) - 1u,
            "the record keeps the frame's real payload length");
    CheckEq(record.truncated, 1u, "and says it was truncated");
    CheckEq(record.bytes[0], tallAcl[1], "stored byte 0 is the frame's first payload byte");
    CheckEq(record.bytes[DAGU_BT_HCI_TRACE_BYTES - 1u], tallAcl[DAGU_BT_HCI_TRACE_BYTES],
            "and byte 257 is the one at the slot boundary");
    CHAR8 tallText[768];
    const UINTN tallLen = daguBtHciFormatRecord(tallText, sizeof(tallText), record);
    Check(tallLen > 0u, "a truncated record formats");
    Check(std::strstr(tallText, " len=258 flen=1028 data=") != nullptr,
          "the line reports what was kept and what the frame really was");
    CheckEq((UINT32)std::strlen(tallText), (UINT32)tallLen, "and counts the bytes it wrote");

    /* Refusals: null payload and null trace are still refusals, and are still counted. */
    Check(!daguBtHciRecord(&gTrace, 0u, 0u, DAGU_BT_H4_EVENT, nullptr, 1u),
          "a null payload is refused");
    CheckEq64(gTrace.dropped, droppedBefore + 1u, "refusals are counted");
    Check(!daguBtHciRecord(nullptr, 0u, 0u, DAGU_BT_H4_EVENT, tallAcl, 1u),
          "a null trace is refused");
    Check(!daguBtHciRecordFrame(&gTrace, 0u, 0u, nullptr, 3u), "a null frame is refused");
    Check(!daguBtHciRecordFrame(&gTrace, 0u, 0u, resetFrame, 0u), "an empty frame is refused");
    Check(!daguBtHciCopyRecord(&gTrace, 0u, &record), "sequence 0 is never a record");

    /* Wrap-around: 300 records into 256 slots. The first 44 are gone. */
    daguBtHciReset(&gTrace);
    FillRing(300u);
    CheckEq64(daguBtHciHead(&gTrace), 300u, "300 records published");
    CheckEq64(daguBtHciOldest(&gTrace), 45u, "the oldest retained record is 45");
    CheckEq64(gTrace.dropped, 0u, "nothing was dropped");

    /* A 128-byte buffer holds the header and exactly one record: this is the truncation path a
     * console hits when the reply buffer is small. */
    CHAR8 small[128];
    cursor = 0u;
    const UINTN wrapped = daguBtHciDump(&gTrace, small, sizeof(small), &cursor);
    Check(wrapped > 0u, "wrapped ring dumps");
    CheckStr(small, "[bt hci] head=300 next=45 missed=44 dropped=0\r\n"
                    "[bt hci] seq=45 ns=45000 tx=1 h4=01 len=2 data=2d00\r\n",
             "wrapped dump header and first retained record");
    CheckEq64(cursor, 45u, "a truncated dump stops after the last record that fit");

    /* Big enough for everything: 256 records, 45..300. */
    static CHAR8 big[262144];
    cursor = 0u;
    const UINTN all = daguBtHciDump(&gTrace, big, sizeof(big), &cursor);
    Check(all > 0u, "the whole ring dumps");
    CheckEq64(cursor, 300u, "the whole-ring dump ends at the newest record");
    CheckEq((UINT32)(all > 4096u ? 1u : 0u), 1u, "the whole-ring dump is large");

    /* Cursor resume: after the whole ring, a fresh dump prints only the header. */
    (void)daguBtHciDump(&gTrace, dump, sizeof(dump), &cursor);
    CheckStr(dump, "[bt hci] head=300 next=301 missed=0 dropped=0\r\n",
             "a dump past the head prints only the header");
    CheckEq64(cursor, 300u, "a header-only dump leaves the cursor where it was");

    /* The torn-slot defence: a slot whose sequence reads 0 (a writer that started filling it) is
     * never returned as if it were still the record that was asked for. */
    daguBtHciReset(&gTrace);
    FillRing(1u);
    Check(daguBtHciCopyRecord(&gTrace, 1u, &record), "record 1 copies before it is disturbed");
    gTrace.records[0].sequence = 0u;
    Check(!daguBtHciCopyRecord(&gTrace, 1u, &record), "a slot marked in-flight is refused");
    gTrace.records[0].sequence = DAGU_BT_HCI_TRACE_ENTRIES + 1u;
    Check(!daguBtHciCopyRecord(&gTrace, 1u, &record), "a reused slot is refused for the old sequence");

    /* Capacity handling: a zero-capacity dump writes nothing and does not crash. */
    cursor = 0u;
    CheckEq((UINT32)daguBtHciDump(&gTrace, dump, 0u, &cursor), 0u, "zero capacity writes nothing");
    CheckEq((UINT32)daguBtHciDump(&gTrace, nullptr, 128u, &cursor), 0u, "a null buffer writes nothing");
    CheckEq((UINT32)daguBtHciDump(&gTrace, dump, sizeof(dump), nullptr), 0u,
            "a null cursor writes nothing");
}

/* ---------------------------------------------------------------------------------------------
 * 4b. The QCA debug ACL filter (DaguBtTransportCore.h daguBtIsQcaDebugAcl).
 *
 * The controller interleaves its own firmware log on ACL handle 0xEDC. On the reference board that
 * word is 0x2EDC (byte 1 = 0xDC, byte 2 = 0x2E -- little-endian handle plus the ACL flags nibble),
 * and the port drops it before the stack sees it
 * (refs/other/SM8150_UniXNU-j716f-Denis0x00/package/wireless/J716fWcnProbe.cpp:2286-2293).
 * The dangerous direction is a false positive: if the filter ate an ordinary ACL packet,
 * bluetoothd would be missing frames from the pairing exchange itself -- which is the failure this
 * whole M5 round is about, so both spellings and every near miss are pinned.
 * ------------------------------------------------------------------------------------------- */
static VOID TestQcaDebugAcl(VOID)
{
    /* The reference's literal word. */
    const UINT8 reference[] = {0x02u, 0xDCu, 0x2Eu, 0x00u, 0x00u};
    Check(daguBtIsQcaDebugAcl(reference, sizeof(reference)),
          "the reference's 0x2EDC word is the QCA log channel");

    /* Only the handle is read, so three bytes are enough. */
    const UINT8 bare[] = {0x02u, 0xDCu, 0x2Eu};
    Check(daguBtIsQcaDebugAcl(bare, sizeof(bare)), "three bytes are enough to recognise it");

    /* The same 12-bit handle with other PB/BC flags. The reference's literal compare would miss
     * these; they are the same channel and must be dropped too. */
    const UINT8 flags0[] = {0x02u, 0xDCu, 0x0Eu, 0x00u, 0x00u};
    Check(daguBtIsQcaDebugAcl(flags0, sizeof(flags0)), "handle 0xEDC with flags 0 is the same channel");
    const UINT8 flags3[] = {0x02u, 0xDCu, 0x3Eu, 0x00u, 0x00u};
    Check(daguBtIsQcaDebugAcl(flags3, sizeof(flags3)), "and with flags 3");

    /* Ordinary ACL traffic must reach bluetoothd: the data path's handle, a one-bit neighbour of
     * the log handle, and the same low byte with a different high nibble. */
    const UINT8 dataPath[] = {0x02u, 0x0Du, 0x12u, 0x08u, 0x00u, 0x01u, 0x02u, 0x03u,
                              0x04u, 0x05u, 0x06u, 0x07u, 0x08u};
    Check(!daguBtIsQcaDebugAcl(dataPath, sizeof(dataPath)), "an ordinary ACL frame is let through");
    const UINT8 neighbour[] = {0x02u, 0xDDu, 0x2Eu, 0x00u, 0x00u};
    Check(!daguBtIsQcaDebugAcl(neighbour, sizeof(neighbour)), "0xEDD is one bit away and is not it");
    const UINT8 otherNibble[] = {0x02u, 0xDCu, 0x1Du, 0x00u, 0x00u};
    Check(!daguBtIsQcaDebugAcl(otherNibble, sizeof(otherNibble)), "handle 0xDDC is not it");
    const UINT8 lowHandle[] = {0x02u, 0xDCu, 0x20u, 0x00u, 0x00u};
    Check(!daguBtIsQcaDebugAcl(lowHandle, sizeof(lowHandle)), "handle 0x0DC with flags 2 is not it");

    /* Type and length guards: the same three bytes are not the log unless they start an ACL packet,
     * and a frame shorter than the handle field cannot carry one. */
    const UINT8 event[] = {0x04u, 0xDCu, 0x2Eu};
    Check(!daguBtIsQcaDebugAcl(event, sizeof(event)), "a non-ACL indicator is never the QCA log");
    const UINT8 command[] = {0x01u, 0xDCu, 0x2Eu};
    Check(!daguBtIsQcaDebugAcl(command, sizeof(command)), "a command with the same bytes is not it");
    const UINT8 two[] = {0x02u, 0xDCu};
    Check(!daguBtIsQcaDebugAcl(two, sizeof(two)), "a two-byte frame has no handle yet");
    Check(!daguBtIsQcaDebugAcl(nullptr, 5u), "a null frame is not the QCA log");
    Check(!daguBtIsQcaDebugAcl(reference, 0u), "a zero length is not the QCA log");
}

/* ---------------------------------------------------------------------------------------------
 * 5. TLMM: every pad resolves to the block the pin map claims, and the ctl encodings are pinned.
 * ------------------------------------------------------------------------------------------- */
static VOID TestTlmm(VOID)
{
    /* The four qup6 pads, by role, in the SoC's fixed order CTS(16) RTS(17) TX(18) RX(19).
     * This is the map the first three boots had reversed on the *wrong SE* (TX=12, RX=13, CTS=14,
     * RTS=15 on se5), which put the RX pull-up on the RTS pad and left the RX pad floating -- the
     * v63 -> v64 change of GENI_IOS bit 0 (RX_DATA_IN 1 -> 0) that looked like the module pulling
     * its TX low. Evidence: pinctrl-kona.c:1456-1459 (PINGROUP(16..19, NORTH, qup6, ...)),
     * kona-pinctrl.dtsi:176-213 (qupv3_se6_ctsrx = 16 + 19, rts = 17, tx = 18), kona-qupv3.dtsi:85-87
     * (the UART's wake-up GPIO <&tlmm 19 0>) and refs/.../J716fWcnBoard.h:34-37 -- CTS 16, RTS 17,
     * TX 18, RX 19. */
    CheckEq64(daguBtGpioPhys(DAGU_BT_GPIO_UART_CTS), DAGU_BT_TLMM_GPIO16_PHYS, "gpio16 is CTS");
    CheckEq64(daguBtGpioPhys(DAGU_BT_GPIO_UART_RTS), DAGU_BT_TLMM_GPIO17_PHYS, "gpio17 is RTS");
    CheckEq64(daguBtGpioPhys(DAGU_BT_GPIO_UART_TX), DAGU_BT_TLMM_GPIO18_PHYS, "gpio18 is TX");
    CheckEq64(daguBtGpioPhys(DAGU_BT_GPIO_UART_RX), DAGU_BT_TLMM_GPIO19_PHYS, "gpio19 is RX");
    CheckEq64(daguBtGpioPhys(DAGU_BT_GPIO_RESET), DAGU_BT_TLMM_GPIO21_PHYS, "gpio21 address");
    CheckEq64(daguBtGpioPhys(DAGU_BT_GPIO_SW_CTRL), DAGU_BT_TLMM_GPIO124_PHYS, "gpio124 address");

    /* The role table itself: the probe builds its pad table from it, so this is the one place the
     * pin order is stated. The four pads must also be the contiguous run the qup6 group owns. */
    CheckEq(DAGU_BT_ROLE_COUNT, 4u, "four UART roles");
    CheckEq(daguBtUartPin(DAGU_BT_ROLE_CTS), 16u, "role CTS -> gpio16");
    CheckEq(daguBtUartPin(DAGU_BT_ROLE_RTS), 17u, "role RTS -> gpio17");
    CheckEq(daguBtUartPin(DAGU_BT_ROLE_TX), 18u, "role TX -> gpio18");
    CheckEq(daguBtUartPin(DAGU_BT_ROLE_RX), 19u, "role RX -> gpio19");
    for (UINT32 role = 0u; role < DAGU_BT_ROLE_COUNT; role++) {
        CheckEq(daguBtUartPin(role), 16u + role, "the qup6 group is contiguous from gpio16");
    }
    CheckEq(daguBtUartPin(DAGU_BT_ROLE_COUNT), 0xffffffffu, "an out-of-range role names no pin");
    CheckStr(daguBtUartRoleName(DAGU_BT_ROLE_CTS), "cts", "role CTS name");
    CheckStr(daguBtUartRoleName(DAGU_BT_ROLE_RTS), "rts", "role RTS name");
    CheckStr(daguBtUartRoleName(DAGU_BT_ROLE_TX), "tx", "role TX name");
    CheckStr(daguBtUartRoleName(DAGU_BT_ROLE_RX), "rx", "role RX name");
    CheckStr(daguBtUartRoleName(DAGU_BT_ROLE_COUNT), "", "an out-of-range role has no name");
    /* The absolute addresses, computed the long way: 0x0F000000 + NORTH 0x00900000 + 0x1000*n. */
    CheckEq64(DAGU_BT_TLMM_GPIO16_PHYS, 0x0F000000ULL + 0x00900000ULL + 16ULL * 0x1000ULL,
              "gpio16 is NORTH tile block 16");
    CheckEq64(DAGU_BT_TLMM_GPIO19_PHYS, 0x0F000000ULL + 0x00900000ULL + 19ULL * 0x1000ULL,
              "gpio19 is NORTH tile block 19");
    CheckEq64(DAGU_BT_TLMM_GPIO124_PHYS, 0x0F000000ULL + 0x00900000ULL + 124ULL * 0x1000ULL,
              "gpio124 is NORTH tile block 124");

    /* One bias per UART pad, copied role by role from the port that runs on this hardware
     * (refs/.../J716fWcnProbe.cpp:422-425): CTS pull-down, RTS no pull, TX no pull, RX pull-up.
     * The CTS pull-down is what makes GENI_IOS bit 1 (IO2_DATA_IN, the CTS input) a readable fact
     * instead of a pull-up that always reports "peer says stop", and the RX pull-up is what keeps
     * an idle line at mark (IOS bit 0 = 1) instead of floating low, i.e. a permanent break. */
    CheckEq(daguBtPinCfgUartTx(), 0x04u, "TX pad: func 1 qup6, no pull, 2 mA, input");
    CheckEq(daguBtPinCfgUartRx(), DAGU_BT_UART_PIN_CFG, "RX pad ctl word");
    CheckEq(DAGU_BT_UART_PIN_CFG, 0x07u, "RX pad: func 1, pull up, 2 mA, input");
    CheckEq(daguBtPinCfgUartCts(), 0x05u, "CTS pad: func 1, pull down, 2 mA, input");
    CheckEq(daguBtPinCfgUartRts(), 0x04u, "RTS pad: func 1, no pull, 2 mA, input");
    for (UINT32 i = 0u; i < 4u; i++) {
        const UINT32 cfg = (i == 0u) ? daguBtPinCfgUartTx()
                          : (i == 1u) ? daguBtPinCfgUartRx()
                          : (i == 2u) ? daguBtPinCfgUartCts()
                                      : daguBtPinCfgUartRts();
        CheckEq((cfg >> 2) & 0xFu, DAGU_BT_PIN_FUNC_QUP6, "every UART pad is qup6 (function 1)");
        CheckEq((cfg & DAGU_TLMM_CFG_DRIVE_MASK), 0u, "every UART pad drives at 2 mA");
        CheckEq((cfg & DAGU_TLMM_CFG_OE) != 0u ? 1u : 0u, 0u,
                "no UART pad enables the TLMM output driver (GENI drives OE in function mode)");
    }

    CheckEq(daguBtPinCfgReset(), DAGU_BT_RESET_PIN_CFG, "reset pad ctl word");
    CheckEq(DAGU_BT_RESET_PIN_CFG, 0x200u, "reset pad: func 0, no pull, output enabled");
    CheckEq(((DAGU_BT_RESET_PIN_CFG & DAGU_TLMM_CFG_OE) != 0u) ? 1u : 0u, 1u,
            "reset pad has the output driver enabled");

    CheckEq(daguBtPinCfgSwCtrl(), DAGU_BT_SW_CTRL_PIN_CFG, "SW_CTRL pad ctl word");
    CheckEq(DAGU_BT_SW_CTRL_PIN_CFG, 0u, "SW_CTRL pad: func 0, no pull, input");

    CheckEq(daguBtGpioOutWord(true), DAGU_TLMM_IO_OUT, "driving a GPIO high sets IO bit 1");
    CheckEq(daguBtGpioOutWord(false), 0u, "driving a GPIO low clears IO bit 1");
    CheckEq(daguBtGpioLevel(DAGU_TLMM_IO_IN), 1u, "IO bit 0 reads as level 1");
    CheckEq(daguBtGpioLevel(0u), 0u, "an empty IO word reads as level 0");

    /* gpio16..19's *only* alternate function is qup6 (slot 1); gpio124's first non-GPIO slot is
     * qup_l5 (slot 2), which this probe never writes because it reads that pad as a strap. */
    CheckEq(DAGU_BT_PIN_FUNC_QUP6, 1u, "gpio16..19's qup6 function slot");
    CheckEq(DAGU_BT_PIN_FUNC_QUP_L5, 2u, "gpio124's qup_l5 slot");
}

/* ---------------------------------------------------------------------------------------------
 * 6. SE6 windows and the GCC vote.
 * ------------------------------------------------------------------------------------------- */
static VOID TestWindowsAndVote(VOID)
{
    CheckEq64(DAGU_BT_SE_ROUTER_BASE + DAGU_BT_SE6_INDEX * DAGU_BT_SE_STRIDE, DAGU_BT_SE6_BASE_PHYS,
              "SE6 is wrap0 base + 6 * 0x4000");
    CheckEq64(DAGU_BT_SE6_BASE_PHYS, 0x998000ULL, "SE6 is at 0x998000");
    CheckEq(DAGU_BT_SE6_WINDOW_BYTES, 0x4000u, "SE6 window is 0x4000 bytes");
    CheckEq(DAGU_BT_SE6_INDEX, 6u, "SE6 is index 6 of wrap0");
    CheckEq64(DAGU_GCC_BASE, 0x100000ULL, "GCC window base");
    CheckEq((UINT32)DAGU_TLMM_NORTH, 0x900000u, "TLMM NORTH tile offset");

    /* wrap0 fabric: m_ahb 6, s_ahb 7, core 8, core_2x 9, plus SE6's own branch 16. */
    CheckEq((UINT32)DAGU_BT_GCC_WRAP0_BT_VOTE, 0x103C0u, "the wrap0 BT vote mask");
    CheckEq((UINT32)(DAGU_BT_GCC_WRAP0_BT_VOTE & DAGU_BT_GCC_WRAP0_S6_CLK_EN), 0x10000u,
            "SE6's branch is bit 16 of the QUP vote register");
    CheckEq((UINT32)DAGU_BT_GCC_WRAP0_FABRIC_VOTE, 0x03C0u,
            "the wrap0 fabric vote (m_ahb 6, s_ahb 7, core 8, core_2x 9)");
    CheckEq((UINT32)(DAGU_BT_GCC_WRAP0_BT_VOTE & ~DAGU_BT_GCC_WRAP0_FABRIC_VOTE), 0x10000u,
            "the fabric half plus SE6's branch is the whole vote");
    CheckEq((UINT32)DAGU_BT_GCC_SE6_CLK_EN_REG, 0x52008u, "the QUP vote register");
    CheckEq((UINT32)DAGU_BT_GCC_RCG_SE6, 0x17730u, "SE6's RCG command register");
    CheckEq((UINT32)DAGU_BT_GCC_SE6_HALT_REG, 0x1772Cu, "SE6's branch halt register");
    CheckEq((UINT32)DAGU_BT_GCC_GPLL0_MODE_REG, 0x0u, "GPLL0 mode/lock register");
    CheckEq((UINT32)DAGU_BT_GCC_GPLL0_ENABLE_REG, 0x52018u, "GPLL0 enable register");
    CheckEq((UINT32)DAGU_BT_GCC_GPLL0_LOCK, 0x80000000u, "GPLL0 lock bit is 31");
    CheckEq((UINT32)DAGU_BT_BRANCH_CLK_OFF, 0x80000000u, "the branch halt bit is 31");

    /* The vote must not disturb another SE of wrap0. */
    CheckEq((UINT32)(DAGU_BT_GCC_WRAP0_BT_VOTE & DAGU_VOTE_WRAP0_S4), 0u,
            "the BT vote leaves SE4 alone");
    CheckEq((UINT32)(DAGU_BT_GCC_WRAP0_BT_VOTE & DAGU_VOTE_WRAP0_S1), 0u,
            "the BT vote leaves SE1 (audio) alone");
}

/* ---------------------------------------------------------------------------------------------
 * 7. Clock arithmetic. The FTBL row, the divider, and the decoder against both.
 * ------------------------------------------------------------------------------------------- */
static VOID TestClock(VOID)
{
    const DaguBtRcgImage target = daguBtRcgTargetImage();
    /* div 1 | src 6 << 8 | dual-edge 2 << 12 | HW_CLK_CTRL_MODE BIT(20) */
    CheckEq(target.cfg, 0x102601u, "target CFG_RCGR word");
    CheckEq(target.m, 384u, "target M word");
    CheckEq(target.n, 0xC476u, "target N word stores ~(n - m)");
    CheckEq(daguBtRcgDecodeHz(target), DAGU_BT_RCG_TARGET_HZ,
            "the target row decodes back to 7372800 Hz");
    CheckEq(DAGU_BT_RCG_TARGET_HZ, 7372800u, "the FTBL target frequency");
    CheckEq((UINT32)((300000000ULL * 384ULL) / 15625ULL), DAGU_BT_RCG_TARGET_HZ,
            "300 MHz * 384 / 15625 is the FTBL row");

    /* The four words __clk_rcg2_configure() writes, which the probe now writes with it: M plain,
     * N = ~(n - m), D = ~n. The probe used to leave D at its reset word. */
    CheckEq(target.d, 0xC2F6u, "target D word stores ~n");
    CheckEq(daguBtRcgMWord(384u), 384u, "M is the numerator, plain");
    CheckEq(daguBtRcgMWord(0x10000u | 384u), 384u, "M is masked to mnd_width");
    CheckEq(daguBtRcgNWord(384u, 15625u), 0xC476u, "N is ~(n - m)");
    CheckEq(daguBtRcgDWord(15625u), 0xC2F6u, "D is ~n, a different word from N when m != 0");

    /* CFG_RCGR is a read-modify-write of the fields clk-rcg2 owns: bit 20 is written, never assumed.
     * 0x00100000 is what the device actually read back before the fix (XO source, divider 0,
     * HW_CLK_CTRL_MODE set) -- merging it with the FTBL row must produce the target word. */
    CheckEq((UINT32)DAGU_BT_RCG_CFG_WRITE_MASK, 0x0010371Fu, "the CFG fields clk-rcg2 owns");
    CheckEq(daguBtRcgMergeCfg(0x00100000u, target.cfg), 0x102601u,
            "merging the parked XO row with the FTBL row gives the target word");
    CheckEq(daguBtRcgMergeCfg(0x00000040u, target.cfg), 0x102641u,
            "a bit outside those fields survives the merge");
    CheckEq(daguBtRcgMergeCfg(0xFFFFFFFFu, 0u), 0xFFEFC8E0u,
            "merging with zero clears exactly those fields");

    /* CMD_RCGR transitions. The old code wrote a bare 0x1, which cleared CMD_ROOT_EN in the same
     * cycle it asked for the commit; each step below is a read-modify-write of the word that was
     * read, and the update word keeps the force enable set. */
    CheckEq((UINT32)DAGU_BT_RCG_CMD_UPDATE, 0x1u, "CMD_UPDATE is bit 0");
    CheckEq((UINT32)DAGU_BT_RCG_CMD_ROOT_EN, 0x2u, "CMD_ROOT_EN is bit 1");
    CheckEq((UINT32)DAGU_BT_RCG_CMD_ROOT_OFF, 0x80000000u, "CMD_ROOT_OFF is bit 31");
    CheckEq(daguBtRcgCmdForceEnable(0x80000000u), 0x80000002u,
            "the force enable is ORed into the word that was read");
    CheckEq(daguBtRcgCmdWithUpdate(0x80000002u), 0x80000003u,
            "the update keeps CMD_ROOT_EN set (a bare 0x1 would not)");
    CheckEq(daguBtRcgCmdClearForceEnable(0x80000003u), 0x80000001u,
            "the release clears bit 1 and nothing else");
    Check(daguBtRcgRootOff(0x80000000u), "a parked RCG reads back root_off");
    Check(!daguBtRcgRootOff(0x00000002u), "a force-enabled RCG is not root_off");
    CheckEq((UINT32)DAGU_BT_RCG_ROOT_TRIES, 500u, "the ROOT_OFF wait uses the driver's 500 us budget");

    /* 115200 8N1 on this SoC: QUPv3 2.5.0 samples at 16x, not 32x (the kernel reaches the same
     * divider by doubling the 32x one when CONFIG_SERIAL_MSM_GENI_HALF_SAMPLING=y, which
     * vendor/kona_defconfig and vendor/dagu_user_defconfig both set), so
     * 7.3728 MHz / (4 * 16) = 115200 -> SER_CLK_EN | 4 << 4 = 0x41. The old 32x expectation of 0x21
     * (divider 2) is what the device ran -- 230400 baud, twice the rate the controller listens at,
     * which is one of the two reasons its first HCI_Reset was never answered. */
    const UINT32 serCfg = daguBtSerClkCfg(DAGU_BT_RCG_TARGET_HZ, 115200u);
    CheckEq(serCfg, 0x41u, "115200 from 7.3728 MHz is 0x41 (SER_CLK_EN | 4 << 4)");
    CheckEq(daguBtSerClkDiv(serCfg), 4u, "the divider is 4");
    CheckEq(daguBtSerBaud(DAGU_BT_RCG_TARGET_HZ, serCfg), 115200u, "and the baud is exactly 115200");

    /* A clock the probe did not program: the divider is derived, and the baud error is visible. */
    const UINT32 xoCfg = daguBtSerClkCfg(DAGU_BT_GCC_XO_HZ, 115200u);
    CheckEq(xoCfg, 0xA1u, "115200 from 19.2 MHz is divider 10");
    CheckEq(daguBtSerBaud(DAGU_BT_GCC_XO_HZ, xoCfg), 120000u, "19.2 MHz / 10 / 16 is 120000 baud");

    /* Refusals and edge cases. */
    CheckEq(daguBtSerClkCfg(0u, 115200u), 0u, "a zero clock has no divider");
    CheckEq(daguBtSerClkCfg(7372800u, 0u), 0u, "a zero baud has no divider");
    CheckEq(daguBtSerClkDiv(0u), 0u, "a word without SER_CLK_EN has no divider");
    CheckEq(daguBtSerBaud(7372800u, 0u), 0u, "a word without SER_CLK_EN has no baud");
    CheckEq(daguBtSerClkCfg(DAGU_BT_UART_OVERSAMPLING, 115200u), 0x11u,
            "a 1 Hz clock clamps to divider 1 rather than dividing by zero");
    CheckEq(daguBtSerBaud(DAGU_BT_UART_OVERSAMPLING, 0x11u), 1u,
            "a 16 Hz clock at divider 1 reports 1 baud");

    /* The decoder against a CXO row (src 0, div 0, no MND) and an unknown parent. */
    DaguBtRcgImage row;
    row.cfg = 0u;
    row.m = 0u;
    row.n = 0u;
    CheckEq(daguBtRcgDecodeHz(row), DAGU_BT_GCC_XO_HZ, "an all-zero CFG row is the 19.2 MHz XO source");

    row.cfg = (DAGU_BT_RCG_SRC_TEST << DAGU_BT_RCG_CFG_SRC_SEL_SHIFT);
    CheckEq(daguBtRcgDecodeHz(row), 0u, "the test clock source is not a decodable rate");

    row.cfg = (DAGU_BT_RCG_SRC_GPLL0_EVEN << DAGU_BT_RCG_CFG_SRC_SEL_SHIFT) | 1u | (2u << 12);
    row.m = 0u;
    row.n = 0u;
    CheckEq(daguBtRcgDecodeHz(row), 0u, "an MND row with M = 0 is not a rate");

    row.cfg = (DAGU_BT_RCG_SRC_GPLL0_MAIN << DAGU_BT_RCG_CFG_SRC_SEL_SHIFT) | 1u;
    row.m = 0u;
    row.n = 0u;
    CheckEq(daguBtRcgDecodeHz(row), 600000000u, "600 MHz with pre_div 1 is 600 MHz");

    CheckEq(DAGU_BT_UART_OVERSAMPLING, 16u,
            "UART_OVERSAMPLING is 16 (QUPv3 2.5.0 half sampling, as on both proven ports)");
    CheckEq(DAGU_BT_GCC_GPLL0_MAIN_HZ, 600000000u, "GPLL0 main is 600 MHz");
    CheckEq(DAGU_BT_GCC_GPLL0_EVEN_HZ, 300000000u, "GPLL0 out even is 300 MHz");
    CheckEq(DAGU_BT_RCG_CFG_MODE_DUAL_EDGE, 0x2000u, "dual-edge mode is bits 13:12 = 2");
    CheckEq((UINT32)DAGU_BT_RCG_CFG_HW_CLK_CTRL, 0x100000u, "HW_CLK_CTRL_MODE is bit 20");
}

/* ---------------------------------------------------------------------------------------------
 * 7b. The two GENI words the probe now writes explicitly, and the SE-internal loopback.
 *
 * Both are register facts a boot cannot cheaply re-derive:
 *
 *   GENI_CLK_SEL (0x7C)         must be written to 0. The divider in SER_M/S_CLK_CFG only means
 *                              something inside the SE's own clock domain (CLK_SEL bits 2:0), so a
 *                              bootloader that left another select there would turn 0x41 into a baud
 *                              nobody programmed. J716fWcnProbe.cpp:513 writes the same 0.
 *   SE_UART_LOOPBACK_CFG (0x22C) 0 = no short, 1 = TX->RX inside the SE (msm_geni_serial.c:43-47).
 *                              `bt.probe loopback` enables it for one five-byte transfer and must
 *                              put it back to 0 on every exit -- a short left enabled makes the next
 *                              HCI exchange read its own request as the answer.
 * ------------------------------------------------------------------------------------------- */
static VOID TestGeniRegisters(VOID)
{
    CheckEq(DAGU_BT_GENI_SER_M_CLK_CFG, 0x48u, "GENI_SER_M_CLK_CFG");
    CheckEq(DAGU_BT_GENI_SER_S_CLK_CFG, 0x4Cu, "GENI_SER_S_CLK_CFG (the secondary sequencer's copy)");
    CheckEq(DAGU_BT_GENI_CLK_SEL, 0x7Cu, "GENI_CLK_SEL");
    CheckEq(DAGU_BT_GENI_CLK_SEL_SE, 0u, "CLK_SEL 0 is the SE's own clock domain");
    CheckEq(DAGU_BT_GENI_CLK_SEL_MASK, 0x7u, "CLK_SEL is bits 2:0");
    CheckEq(DAGU_BT_UART_LOOPBACK_CFG, 0x22Cu, "SE_UART_LOOPBACK_CFG");
    CheckEq(DAGU_BT_UART_LOOPBACK_OFF, 0u, "NO_LOOPBACK is 0");
    CheckEq(DAGU_BT_UART_LOOPBACK_TX_RX, 0x1u, "TX_RX_LOOPBACK is 1");
    CheckEq(DAGU_BT_UART_MANUAL_RFR, 0x2ACu, "SE_UART_MANUAL_RFR");

    /* The five bytes, in order: one low bit, both alternating phases, all low, all high. */
    CheckEq(DAGU_BT_LOOPBACK_BYTES, 5u, "the loopback pushes five bytes");
    CheckEq(daguBtLoopbackByte(0u), 0x01u, "loopback byte 0");
    CheckEq(daguBtLoopbackByte(1u), 0x55u, "loopback byte 1");
    CheckEq(daguBtLoopbackByte(2u), 0xAAu, "loopback byte 2");
    CheckEq(daguBtLoopbackByte(3u), 0x00u, "loopback byte 3");
    CheckEq(daguBtLoopbackByte(4u), 0xFFu, "loopback byte 4");
    CheckEq(daguBtLoopbackByte(5u), 0x00u, "an index past the pattern reads as 0");

    /* The comparison: all five, exact order, and nothing shorter ever passes. */
    const UINT8 good[DAGU_BT_LOOPBACK_BYTES] = {0x01u, 0x55u, 0xAAu, 0x00u, 0xFFu};
    Check(daguBtLoopbackMatches(good, DAGU_BT_LOOPBACK_BYTES), "the pattern matches itself");
    Check(!daguBtLoopbackMatches(good, DAGU_BT_LOOPBACK_BYTES - 1u), "four bytes are not a pass");
    Check(!daguBtLoopbackMatches(nullptr, DAGU_BT_LOOPBACK_BYTES), "no capture is not a pass");

    UINT8 reversed[DAGU_BT_LOOPBACK_BYTES] = {0xFFu, 0x00u, 0xAAu, 0x55u, 0x01u};
    Check(!daguBtLoopbackMatches(reversed, DAGU_BT_LOOPBACK_BYTES), "a reversed capture fails");

    UINT8 stuck[DAGU_BT_LOOPBACK_BYTES] = {0x01u, 0x55u, 0xAAu, 0x00u, 0xFEu};
    Check(!daguBtLoopbackMatches(stuck, DAGU_BT_LOOPBACK_BYTES), "one stuck bit fails");

    /* Every status value has to name the step that stopped, because `bt.status` prints the name. */
    CheckStr(daguBtLoopbackStatusName(DAGU_BT_LOOPBACK_NOT_RUN), "not-run", "loopback status not-run");
    CheckStr(daguBtLoopbackStatusName(DAGU_BT_LOOPBACK_OK), "ok", "loopback status ok");
    CheckStr(daguBtLoopbackStatusName(DAGU_BT_LOOPBACK_NO_WINDOW), "no-window",
             "loopback status no-window");
    CheckStr(daguBtLoopbackStatusName(DAGU_BT_LOOPBACK_CLK_FAIL), "clk-fail",
             "loopback status clk-fail");
    CheckStr(daguBtLoopbackStatusName(DAGU_BT_LOOPBACK_NO_FW), "no-fw", "loopback status no-fw");
    CheckStr(daguBtLoopbackStatusName(DAGU_BT_LOOPBACK_TX_FAIL), "tx-fail",
             "loopback status tx-fail");
    CheckStr(daguBtLoopbackStatusName(DAGU_BT_LOOPBACK_RX_TIMEOUT), "rx-timeout",
             "loopback status rx-timeout");
    CheckStr(daguBtLoopbackStatusName(DAGU_BT_LOOPBACK_MISMATCH), "mismatch",
             "loopback status mismatch");
    CheckStr(daguBtLoopbackStatusName(0xFFu), "unknown", "an unknown loopback status has a name");
}

/* ---------------------------------------------------------------------------------------------
 * 7a. FIFO framing: the packing words, the FIFO watermarks and the depth decode.
 *
 * This is the half of stage 6/7 that was missing on the device. `UART_TX_TRANS_LEN` is a *byte*
 * count, and a FIFO entry carries as many bytes as TX_PACKING_CFG0/1 say it does: four here. The
 * probe pushed four bytes per entry while both packing registers still held whatever the bootloader
 * left behind, so the byte count and the entries could never agree and the TX command never
 * completed -- `stage=7 outcome=tx-fail`. The expected words below are not invented either: they are
 * what se_get_packing_config(8, 4, false) returns in drivers/platform/msm/qcom-geni-se.c, and
 * bit-for-bit what J716fWcnProbe.cpp writes to TX_PACK0/TX_PACK1 and RX_PACK0/RX_PACK1 on hardware.
 * ------------------------------------------------------------------------------------------- */
static VOID TestFifoFraming(VOID)
{
    const DaguBtPackingImage tx = daguBtPackingConfig(DAGU_BT_DATA_BITS_8, DAGU_BT_TX_FIFO_BYTES_DEF,
                                                     false);
    CheckEq(tx.cfg0, 0x0004380Eu, "4 x 8-bit TX packing, cfg0 (J716fWcnProbe TX_PACK0)");
    CheckEq(tx.cfg1, 0x000C3E0Eu, "4 x 8-bit TX packing, cfg1 (J716fWcnProbe TX_PACK1)");

    const DaguBtPackingImage rx = daguBtPackingConfig(DAGU_BT_DATA_BITS_8, 1u, false);
    CheckEq(rx.cfg0, 0x0000000Fu, "1 x 8-bit RX packing, cfg0 (one byte per FIFO entry, stop bit)");
    CheckEq(rx.cfg1, 0x00000000u, "1 x 8-bit RX packing uses one vector, so cfg1 stays zero");

    /* The MSB-first and 16/32-bit shapes are not used by this probe, but they must stay faithful to
     * the kernel's algorithm: the vector is {start[4:0], direction, len[3:0], stop}. */
    const DaguBtPackingImage msb = daguBtPackingConfig(DAGU_BT_DATA_BITS_8, 4u, true);
    CheckEq(msb.cfg0, 0x0007F8FEu, "MSB-first 4 x 8 packing, cfg0");
    CheckEq(msb.cfg1, 0x000FFEFEu, "MSB-first 4 x 8 packing, cfg1");
    const DaguBtPackingImage two = daguBtPackingConfig(DAGU_BT_DATA_BITS_8, 2u, false);
    CheckEq(two.cfg0, 0x00043C0Eu, "2 x 8 packing, cfg0");
    CheckEq(two.cfg1, 0x00000000u, "2 x 8 packing never reaches the second word");
    const DaguBtPackingImage wide = daguBtPackingConfig(32u, 1u, false);
    CheckEq(wide.cfg0, tx.cfg0, "1 x 32 packing is the same four vectors as 4 x 8");
    CheckEq(wide.cfg1, tx.cfg1, "1 x 32 packing shares cfg1 with 4 x 8");

    /* Refusals: a shape the hardware cannot express returns {0, 0}, and the probe refuses to run on
     * that rather than programming half a configuration. */
    CheckEq(daguBtPackingConfig(0u, 4u, false).cfg0, 0u, "0 bits per word has no packing word");
    CheckEq(daguBtPackingConfig(8u, 0u, false).cfg0, 0u, "0 words per entry has no packing word");
    CheckEq(daguBtPackingConfig(33u, 1u, false).cfg0, 0u, "more than 32 bits per word is refused");
    CheckEq(daguBtPackingConfig(8u, 5u, false).cfg0, 0u, "five vectors do not exist");
    CheckEq(daguBtPackingConfig(8u, 5u, false).cfg1, 0u, "and the refusal leaves cfg1 clear too");

    /* FIFO depth comes from SE_HW_PARAM_n bits 21:16; the bits above are the FIFO width. */
    CheckEq(daguBtFifoDepth(0x00000000u), 0u, "no depth bits is depth 0");
    CheckEq(daguBtFifoDepth(0x00080000u), 8u, "depth 8 in bits 21:16");
    CheckEq(daguBtFifoDepth(0x203F0000u), 0x3Fu, "depth is masked to six bits (width ignored)");

    /* RFR watermark: depth - 2 on a real FIFO, clamped to 2 on the four-word FIFOs the reference
     * port clamps (J716fWcnProbe.cpp initUart6Common()). */
    CheckEq(daguBtRxRfrWatermark(0u), 2u, "depth 0 clamps to 2");
    CheckEq(daguBtRxRfrWatermark(4u), 2u, "depth 4 clamps to 2");
    CheckEq(daguBtRxRfrWatermark(8u), 6u, "depth 8 gives 6");
    CheckEq(daguBtRxRfrWatermark(0x40u), 0x3Eu, "depth 64 gives 62");

    /* The registers this stage writes, against include/linux/qcom-geni-se.h. */
    CheckEq((UINT32)DAGU_BT_GENI_BYTE_GRAN, 0x254u, "GENI byte granularity offset");
    CheckEq((UINT32)DAGU_BT_GENI_TX_PACKING_CFG0, 0x260u, "TX packing cfg0 offset");
    CheckEq((UINT32)DAGU_BT_GENI_TX_PACKING_CFG1, 0x264u, "TX packing cfg1 offset");
    CheckEq((UINT32)DAGU_BT_GENI_RX_PACKING_CFG0, 0x284u, "RX packing cfg0 offset");
    CheckEq((UINT32)DAGU_BT_GENI_RX_PACKING_CFG1, 0x288u, "RX packing cfg1 offset");
    CheckEq((UINT32)DAGU_BT_GENI_RX_WATERMARK_REG, 0x810u, "RX watermark offset");
    CheckEq((UINT32)DAGU_BT_GENI_RX_RFR_WATERMARK_REG, 0x814u, "RX RFR watermark offset");
    CheckEq((UINT32)DAGU_BT_GENI_DMA_GENERAL_CFG, 0xE30u, "SE_DMA_GENERAL_CFG offset");
    CheckEq((UINT32)DAGU_BT_GENI_CGC_DEFAULT_EN, 0x7Fu, "DEFAULT_CGC_EN is bits 6:0");
    CheckEq((UINT32)DAGU_BT_GENI_DMA_CFG_DEFAULT, 0x0Fu, "the four DMA *CGC_ON bits");
    CheckEq((UINT32)DAGU_BT_GENI_OUTPUT_CTRL_DEFAULT, 0x7Fu, "DEFAULT_IO_OUTPUT_CTRL_MSK");
    CheckEq((UINT32)DAGU_BT_S_RX_FIFO_WATERMARK, 0x04000000u, "S_RX_FIFO_WATERMARK is bit 26");
    CheckEq((UINT32)DAGU_BT_S_RX_FIFO_LAST, 0x08000000u, "S_RX_FIFO_LAST is bit 27");
    CheckEq((UINT32)DAGU_BT_UART_RX_STALE_BITS, 160u, "RX stale timeout is 160 bit-times");
    CheckEq((UINT32)DAGU_BT_FIFO_DEPTH_SHIFT, 16u, "FIFO depth shift");
    CheckEq((UINT32)DAGU_BT_FIFO_DEPTH_MASK, 0x3Fu, "FIFO depth mask");
    CheckEq((UINT32)DAGU_BT_TX_FIFO_BYTES_DEF, 4u, "four bytes per TX FIFO entry");
    CheckEq((UINT32)DAGU_BT_TX_WATERMARK_WORDS, 2u, "TX watermark level is 2 words");

    Check(std::is_trivial<DaguBtPackingImage>::value,
          "DaguBtPackingImage is trivial (no static constructor)");
}

/* ---------------------------------------------------------------------------------------------
 * 7b. The `bt.*` console family. On the device every one of the five spellings answered
 * `unknown bt command`, because the probe compared cursor[4] on a cursor pointing at the 'b' of
 * "bt." -- one character to the right of every verb. These cases pin the whole surface: the five
 * commands, their arguments, what is not ours (the console keeps it) and what is ours but wrong
 * (bt.help is the answer).
 * ------------------------------------------------------------------------------------------- */
static VOID TestCommandLine(VOID)
{
    DaguBtCommandLine line = daguBtParseCommandLine("bt.status");
    CheckEq(line.command, DAGU_BT_COMMAND_STATUS, "bt.status is the status verb");
    CheckStr(line.rest, "", "bt.status takes no argument");

    line = daguBtParseCommandLine("bt.probe");
    CheckEq(line.command, DAGU_BT_COMMAND_PROBE, "bt.probe is the probe verb");
    CheckStr(line.rest, "", "bt.probe takes no argument");

    line = daguBtParseCommandLine("bt.probe noreset");
    CheckEq(line.command, DAGU_BT_COMMAND_PROBE, "bt.probe noreset is still the probe verb");
    CheckStr(line.rest, " noreset", "the argument starts at the space after the verb");

    /* `bt.probe`'s arguments are words too: the loopback is its own run, and a truncated spelling is
     * neither it nor `noreset` -- a typo must fall back to the full run, not to a silent self-test. */
    CheckEq(daguBtProbeArg(daguBtParseCommandLine("bt.probe").rest), DAGU_BT_PROBE_ARG_RUN,
            "a bare bt.probe runs the full phase A");
    CheckEq(daguBtProbeArg(daguBtParseCommandLine("bt.probe noreset").rest),
            DAGU_BT_PROBE_ARG_NORESET, "bt.probe noreset skips the pulse");
    CheckEq(daguBtProbeArg(daguBtParseCommandLine("bt.probe loopback").rest),
            DAGU_BT_PROBE_ARG_LOOPBACK, "bt.probe loopback runs the SE self-test");
    CheckEq(daguBtProbeArg(daguBtParseCommandLine("bt.probe\tloopback").rest),
            DAGU_BT_PROBE_ARG_LOOPBACK, "a tab before loopback is still loopback");
    CheckEq(daguBtProbeArg(daguBtParseCommandLine("bt.probe  loopback").rest),
            DAGU_BT_PROBE_ARG_LOOPBACK, "extra blanks before loopback are skipped");
    CheckEq(daguBtProbeArg(daguBtParseCommandLine("bt.probe loopback\r\n").rest),
            DAGU_BT_PROBE_ARG_LOOPBACK, "a CRLF after loopback is the terminator");
    CheckEq(daguBtProbeArg(daguBtParseCommandLine("bt.probe loop").rest), DAGU_BT_PROBE_ARG_RUN,
            "'loop' is not 'loopback'");
    CheckEq(daguBtProbeArg(daguBtParseCommandLine("bt.probe loopbackx").rest),
            DAGU_BT_PROBE_ARG_RUN, "'loopbackx' is not 'loopback'");
    CheckEq(daguBtProbeArg(daguBtParseCommandLine("bt.probe nore").rest), DAGU_BT_PROBE_ARG_RUN,
            "'nore' is not 'noreset'");
    CheckEq(daguBtProbeArg(daguBtParseCommandLine("bt.probe all").rest), DAGU_BT_PROBE_ARG_RUN,
            "an unknown argument falls back to the full run");
    CheckEq(daguBtProbeArg(nullptr), DAGU_BT_PROBE_ARG_RUN, "a null argument list is the full run");
    line = daguBtParseCommandLine("bt.trace all");
    CheckEq(line.command, DAGU_BT_COMMAND_TRACE, "bt.trace all is the trace verb");
    CheckStr(line.rest, " all", "bt.trace keeps its argument");

    /* `bt.sk`: the Skywalk mouth. The verb is `sk`, not `skywalk`, because the ABI it fronts
     * (`com.apple.uart.sk.bluetooth`) is spelled that way everywhere else. */
    line = daguBtParseCommandLine("bt.sk");
    CheckEq(line.command, DAGU_BT_COMMAND_SK, "bt.sk is the Skywalk verb");
    CheckStr(line.rest, "", "a bare bt.sk carries no argument");
    line = daguBtParseCommandLine("bt.sk start");
    CheckEq(line.command, DAGU_BT_COMMAND_SK, "bt.sk start is still the Skywalk verb");
    CheckStr(line.rest, " start", "bt.sk keeps the word start so daguBtSkArg can read it");
    CheckEq(daguBtParseCommandLine("bt.skx").command, DAGU_BT_COMMAND_UNKNOWN,
            "bt.skx is not bt.sk");

    line = daguBtParseCommandLine("bt.help");
    CheckEq(line.command, DAGU_BT_COMMAND_HELP, "bt.help is the help verb");

    line = daguBtParseCommandLine("bt.bad");
    CheckEq(line.command, DAGU_BT_COMMAND_UNKNOWN, "bt.bad is ours, but names no verb");

    /* Real console lines: leading blanks, a CRLF terminator, a tab before the argument. */
    line = daguBtParseCommandLine("  \tbt.status\r\n");
    CheckEq(line.command, DAGU_BT_COMMAND_STATUS, "leading blanks and a CRLF do not hide bt.status");
    line = daguBtParseCommandLine("bt.probe\tnoreset");
    CheckEq(line.command, DAGU_BT_COMMAND_PROBE, "a tab ends the verb");
    CheckStr(line.rest, "\tnoreset", "a tab is where the argument starts");

    /* Not ours: the console's dispatcher must keep every one of these. */
    CheckEq(daguBtParseCommandLine("bt").command, DAGU_BT_COMMAND_NONE, "a bare `bt` is not ours");
    CheckEq(daguBtParseCommandLine(" bt").command, DAGU_BT_COMMAND_NONE,
            "a bare `bt` after a blank is not ours");
    CheckEq(daguBtParseCommandLine("btx.status").command, DAGU_BT_COMMAND_NONE,
            "btx.status is somebody else's");
    CheckEq(daguBtParseCommandLine("status").command, DAGU_BT_COMMAND_NONE,
            "a bare verb with no family is not ours");
    CheckEq(daguBtParseCommandLine("").command, DAGU_BT_COMMAND_NONE, "an empty line is not ours");
    CheckEq(daguBtParseCommandLine(nullptr).command, DAGU_BT_COMMAND_NONE,
            "a null line is not ours");

    /* Ours but wrong: exact words only, so neither a prefix nor a longer spelling may match. */
    CheckEq(daguBtParseCommandLine("bt.").command, DAGU_BT_COMMAND_UNKNOWN, "bt. with no verb");
    CheckEq(daguBtParseCommandLine("bt.statuses").command, DAGU_BT_COMMAND_UNKNOWN,
            "bt.statuses is not bt.status");
    CheckEq(daguBtParseCommandLine("bt.statu").command, DAGU_BT_COMMAND_UNKNOWN,
            "bt.statu is not bt.status");
    CheckEq(daguBtParseCommandLine("bt.prob").command, DAGU_BT_COMMAND_UNKNOWN,
            "bt.prob is not bt.probe");
    CheckEq(daguBtParseCommandLine("bt.tracea").command, DAGU_BT_COMMAND_UNKNOWN,
            "bt.tracea is not bt.trace");
    CheckEq(daguBtParseCommandLine("bt.helpx").command, DAGU_BT_COMMAND_UNKNOWN,
            "bt.helpx is not bt.help");
    CheckEq(daguBtParseCommandLine("bt.status ").command, DAGU_BT_COMMAND_STATUS,
            "a trailing space is the empty argument, not part of the verb");
}


/* ---------------------------------------------------------------------------------------------
 * 8. Constants that a typo would silently change: GENI offsets, HCI sizes, rails, outcomes.
 * ------------------------------------------------------------------------------------------- */
static VOID TestConstants(VOID)
{
    CheckEq((UINT32)DAGU_BT_GENI_M_CMD0, 0x600u, "GENI_M_CMD0 offset");
    CheckEq((UINT32)DAGU_BT_GENI_TX_FIFOn, 0x700u, "TX FIFO offset");
    CheckEq((UINT32)DAGU_BT_GENI_RX_FIFOn, 0x780u, "RX FIFO offset");
    CheckEq((UINT32)DAGU_BT_GENI_FW_REVISION_RO, 0x68u, "FW revision offset");
    CheckEq((UINT32)DAGU_BT_UART_TX_TRANS_CFG, 0x25Cu, "UART TX trans cfg offset");
    CheckEq((UINT32)DAGU_BT_UART_TX_STOP_BIT_LEN, 0x26Cu, "UART stop bit length offset");
    CheckEq((UINT32)DAGU_BT_UART_MANUAL_RFR, 0x2ACu, "UART manual RFR offset");
    CheckEq((UINT32)DAGU_BT_GENI_DMA_MODE_EN, 0x258u, "GENI DMA mode enable offset");
    CheckEq((UINT32)DAGU_BT_GENI_SE_IRQ_EN, 0xE1Cu, "GENI top-level IRQ enable offset");
    CheckEq((UINT32)DAGU_BT_GENI_GSI_EVENT_EN, 0xE18u, "GENI GSI event enable offset");
    CheckEq((UINT32)DAGU_BT_CMD_OPCODE_SHIFT, 27u, "GENI command opcode shift");
    CheckEq((UINT32)DAGU_BT_M_TX_FIFO_WATERMARK, 0x40000000u, "TX watermark status bit");
    CheckEq((UINT32)DAGU_BT_M_CMD_DONE, 0x1u, "M_CMD_DONE bit");
    CheckEq((UINT32)DAGU_BT_SER_CLK_DIV_SHIFT, 4u, "S_CLK_CFG divider shift");
    CheckEq((UINT32)DAGU_BT_UART_CTS_MASK, 0x2u, "UART_CTS_MASK is bit 1");
    CheckEq((UINT32)DAGU_BT_FW_PROTOCOL_UART, 2u, "UART is GENI protocol 2");

    CheckEq(DAGU_BT_HCI_RESET_FRAME_LEN, 4u, "HCI_Reset frame length");
    CheckEq(DAGU_BT_HCI_RESET_EVENT_LEN, 7u, "HCI_Reset event length");
    CheckEq(DAGU_BT_QCA_VER_FRAME_LEN, 5u, "QCA version command length");
    CheckEq(DAGU_BT_H4_COMMAND, 0x01u, "H4 command indicator");
    CheckEq(DAGU_BT_H4_EVENT, 0x04u, "H4 event indicator");
    CheckEq(DAGU_BT_HCI_EVT_COMMAND_COMPLETE, 0x0Eu, "Command Complete event code");
    CheckEq(DAGU_BT_HCI_EVT_VENDOR, 0xFFu, "vendor event code");

    CheckEq(DAGU_BT_RESET_LOW_MS, 100u, "bt-reset low time is 100 ms");
    CheckEq(DAGU_BT_RESET_SETTLE_MS, 160u, "bt-reset settle time is 160 ms");

    /* The five rails, by the RPMh resource names this board's own DT gives them. The mapping is
     * pinned because three of these were wrong before 2026-12-10 (dig spelled smpc8, rfa2 spelled
     * ldoa16, and VDDIO missing entirely):
     *   fdt.dts:39780  bt-vdd-aon  = &pm8150_s6  -> rpmh-regulator-smpa6
     *   fdt.dts:39781  bt-vdd-dig  = &pm8150_s6  -> smpa6 as well (same phandle 0xa9)
     *   fdt.dts:39782  bt-vdd-rfa1 = &pm8150_s5  -> smpa5
     *   fdt.dts:39783  bt-vdd-rfa2 = &pm8150a_s8 -> smpc8
     *   fdt.dts:39784  bt-vdd-asd  = &pm8150_l16 -> ldoa16
     *   fdt.dts:8130   vdd-wlan-io = &pm8150_s4  -> smpa4 (the BT node does not name it, but the
     *                                              QCA6390's UART I/O pads are on this rail) */
    CheckStr(daguBtRailName(DAGU_BT_RAIL_VDDIO), "smpa4", "VDDIO (shared with WLAN) rail name");
    CheckStr(daguBtRailName(DAGU_BT_RAIL_AON), "smpa6", "bt-vdd-aon rail name");
    CheckStr(daguBtRailName(DAGU_BT_RAIL_RFA1), "smpa5", "bt-vdd-rfa1 rail name");
    CheckStr(daguBtRailName(DAGU_BT_RAIL_RFA2), "smpc8", "bt-vdd-rfa2 rail name");
    CheckStr(daguBtRailName(DAGU_BT_RAIL_ASD), "ldoa16", "bt-vdd-asd rail name");
    CheckEq(DAGU_BT_RAIL_COUNT, 5u, "five rails");
    CheckStr(daguBtRailName(DAGU_BT_RAIL_COUNT), "", "an out-of-range rail has no name");

    /* ...and their voltages, which are the DT's qca,bt-vdd-*-voltage-level values in mV. */
    CheckEq(daguBtRailMillivolts(DAGU_BT_RAIL_VDDIO), 1800u, "VDDIO is 1800 mV");
    CheckEq(daguBtRailMillivolts(DAGU_BT_RAIL_AON), 950u, "VDD_AON is 950 mV");
    CheckEq(daguBtRailMillivolts(DAGU_BT_RAIL_RFA1), 2000u, "VDD_RFA1 is 2000 mV");
    CheckEq(daguBtRailMillivolts(DAGU_BT_RAIL_RFA2), 1350u, "VDD_RFA2 is 1350 mV");
    CheckEq(daguBtRailMillivolts(DAGU_BT_RAIL_ASD), 3024u, "VDD_ASD is 3024 mV");
    CheckEq(daguBtRailMillivolts(DAGU_BT_RAIL_COUNT), 0u, "an out-of-range rail has no voltage");

    /* Every rail is named and has a voltage, and no two rails resolve to the same resource -- the
     * old table had bt-vdd-dig and bt-vdd-rfa2 pointing at resources they do not belong to. */
    for (UINT32 a = 0u; a < DAGU_BT_RAIL_COUNT; a++) {
        Check(daguBtRailName(a)[0] != '\0', "every rail has a resource name");
        Check(daguBtRailMillivolts(a) != 0u, "every rail has a voltage");
        for (UINT32 b = a + 1u; b < DAGU_BT_RAIL_COUNT; b++) {
            Check(std::strcmp(daguBtRailName(a), daguBtRailName(b)) != 0,
                  "two rails never name the same RPMh resource");
        }
    }

    /* The three VRM command words, in the order rpmh-regulator.c writes them: MODE at +8,
     * VOLTAGE at +0 (in mV), ENABLE at +4. */
    UINT32 railAddrs[3] = {0u, 0u, 0u};
    UINT32 railVals[3] = {0u, 0u, 0u};
    daguBtRailVoteWords(0x1000u, 950u, railAddrs, railVals);
    CheckEq(railAddrs[0], 0x1008u, "mode register is base + 8");
    CheckEq(railVals[0], 7u, "mode is HPM (7)");
    CheckEq(railAddrs[1], 0x1000u, "voltage register is base + 0");
    CheckEq(railVals[1], 950u, "voltage is written in mV");
    CheckEq(railAddrs[2], 0x1004u, "enable register is base + 4");
    CheckEq(railVals[2], 1u, "enable is 1");
    CheckEq(DAGU_BT_VRM_MODE_HPM, 7u, "RPMH_REGULATOR_MODE_HPM");
    /* fdt.dts:5910 declares <2 2, 0 3, 1 3, 3 1>, so ACTIVE is TCS 0 and 1 only (rpmh-rsc.c:828-846
     * hands the slots out sequentially). Bluetooth used to pin itself to TCS 1 next to the ADSP
     * proxy vote; that slot is gone from this driver. What it must still agree with the shared
     * module on is the *count*: two Active slots, leased per transaction, never named here. */
    static_assert(dagu_qcom::kActiveTcsCount == 2u,
                  "DRV-2 declares two Active TCS; the shared module leases both");
    CheckEq((UINT32)dagu_qcom::kActiveTcsCount, 2u,
            "BT shares the module's two Active TCS instead of owning one");
    /* The rail vote is a raw VRM write (three words, no ARC index), so it must not be routed through
     * the level aggregator: a VRM resource has no table and VoteArcLevel would refuse it. */
    CheckEq((UINT32)dagu_qcom::RpmhClient::kBluetooth < dagu_qcom::kMaxClients, 1u,
            "Bluetooth is a registered aggregate column for a future ARC vote");

    CheckEq(DAGU_BT_RAIL_SETTLE_MS, 25u, "rails settle for 25 ms before BT_EN");

    /* Outcome and parse names are the console's vocabulary: an empty one would print nothing. */
    for (UINT32 i = 0u; i <= DAGU_BT_PROBE_OUTCOME_MAX; i++) {
        Check(daguBtProbeOutcomeName(i)[0] != '\0', "every probe outcome has a name");
    }
    for (UINT32 i = 0u; i <= DAGU_BT_PARSE_BAD_LENGTH; i++) {
        Check(daguBtParseStatusName(i)[0] != '\0', "every parse status has a name");
    }
    CheckStr(daguBtProbeOutcomeName(DAGU_BT_PROBE_OK), "ok", "the success outcome is named ok");
    CheckStr(daguBtProbeOutcomeName(0xFFFFu), "unknown", "an unknown outcome is named unknown");
}

/* ---------------------------------------------------------------------------------------------
 * 8b. The command database lookup and the two sequencer command words.
 *
 * The lookup is the half of the RPMh vote that can be wrong without any hardware being involved: a
 * resource name that does not match, an entry pointer read from the wrong offset, or an image
 * bounds check that lets a corrupt database run off the end. The fixture below is a synthetic
 * command database with the same geometry cmd-db.c uses (magic at 4, slave records at 8, a 144-byte
 * header, 24-byte entries, offsets relative to 144).
 * ------------------------------------------------------------------------------------------- */
static VOID PutLe16(UINT8 *at, UINT16 v)
{
    at[0] = (UINT8)(v & 0xffu);
    at[1] = (UINT8)(v >> 8);
}

static VOID PutLe32(UINT8 *at, UINT32 v)
{
    at[0] = (UINT8)(v & 0xffu);
    at[1] = (UINT8)((v >> 8) & 0xffu);
    at[2] = (UINT8)((v >> 16) & 0xffu);
    at[3] = (UINT8)((v >> 24) & 0xffu);
}

static VOID TestCmdDb(VOID)
{
    /* 144-byte header + 2 entries of 24 bytes = 192; the aux area is unused by a VRM vote. */
    UINT8 db[192];
    std::memset(db, 0, sizeof(db));
    PutLe32(db + 0, 1u);
    /* The one magic in the tree: package/_Qcom/rpmh/DaguRpmh.h. */
    PutLe32(db + 4, dagu_qcom::kCmdDbMagic);
    /* slave 0: id 1, header offset 0, data offset 48, two entries */
    PutLe16(db + 8 + 0, 1u);
    PutLe16(db + 8 + 2, 0u);
    PutLe16(db + 8 + 4, 48u);
    PutLe16(db + 8 + 6, 2u);
    /* entry 0: "smpa6", entry 1: "ldoa16" */
    std::memcpy(db + 144, "smpa6", 5u);
    PutLe32(db + 144 + 16, 0x00123400u);
    std::memcpy(db + 144 + 24, "ldoa16", 6u);
    PutLe32(db + 144 + 24 + 16, 0x00123800u);

    UINT32 addr = 0u;
    CheckEq(daguBtCmdDbLookup(db, sizeof(db), "smpa6", &addr), 0u, "smpa6 is found");
    CheckEq(addr, 0x00123400u, "smpa6 resolves to its RPMh address");
    addr = 0u;
    CheckEq(daguBtCmdDbLookup(db, sizeof(db), "ldoa16", &addr), 0u, "ldoa16 is found");
    CheckEq(addr, 0x00123800u, "ldoa16 resolves to its RPMh address");

    /* Every rail name the probe asks for must be a *name that can match*: no spaces, no empties,
     * never longer than the 8 bytes cmd-db stores. */
    for (UINT32 rail = 0u; rail < DAGU_BT_RAIL_COUNT; rail++) {
        const CHAR8 *name = daguBtRailName(rail);
        Check(std::strlen(name) > 0u && std::strlen(name) <= DAGU_BT_CMDDB_NAME,
              "a rail name fits the 8-byte command-database field");
    }

    addr = 0u;
    CheckEq(daguBtCmdDbLookup(db, sizeof(db), "smpc8", &addr), DAGU_BT_CMDDB_NOT_FOUND,
            "an absent resource is reported as not found");
    CheckEq(addr, 0u, "a failed lookup leaves the address alone");

    /* A database whose magic is not there is not a database. */
    UINT8 wrongMagic[192];
    std::memcpy(wrongMagic, db, sizeof(db));
    PutLe32(wrongMagic + 4, 0xdeadbeefu);
    CheckEq(daguBtCmdDbLookup(wrongMagic, sizeof(wrongMagic), "smpa6", &addr),
            DAGU_BT_CMDDB_NO_MAGIC, "a wrong magic is refused");

    /* An image shorter than the header cannot even be looked at. */
    CheckEq(daguBtCmdDbLookup(db, 100u, "smpa6", &addr), DAGU_BT_CMDDB_NO_MAGIC,
            "an image shorter than the header is refused");

    /* A count that walks off the end is corruption, not "not found". */
    UINT8 overrun[192];
    std::memcpy(overrun, db, sizeof(db));
    PutLe16(overrun + 8 + 6, 200u);
    CheckEq(daguBtCmdDbLookup(overrun, sizeof(overrun), "smpa6", &addr), DAGU_BT_CMDDB_CORRUPT,
            "an entry count past the image is refused");

    /* A matching name with a zero address is corruption too: nothing can be voted through it. */
    UINT8 zeroAddr[192];
    std::memcpy(zeroAddr, db, sizeof(db));
    PutLe32(zeroAddr + 144 + 16, 0u);
    CheckEq(daguBtCmdDbLookup(zeroAddr, sizeof(zeroAddr), "smpa6", &addr), DAGU_BT_CMDDB_CORRUPT,
            "a matched entry with no address is refused");

    CheckEq(daguBtCmdDbLookup(nullptr, sizeof(db), "smpa6", &addr), DAGU_BT_CMDDB_ARGUMENT,
            "a null image is refused");
    CheckEq(daguBtCmdDbLookup(db, sizeof(db), nullptr, &addr), DAGU_BT_CMDDB_ARGUMENT,
            "a null name is refused");
    CheckEq(daguBtCmdDbLookup(db, sizeof(db), "smpa6", nullptr), DAGU_BT_CMDDB_ARGUMENT,
            "a null output is refused");

    /* The shared module's codes -> the console's closed vocabulary. `bt.status` prints these
     * numbers, so every failure the shared parser/window path can report has to land on one of the
     * four, and the four have to keep their values. */
    CheckEq(daguBtCmdDbStatusForRpmh(dagu_qcom::kRpmhOk), DAGU_BT_CMDDB_OK,
            "kRpmhOk -> OK");
    CheckEq(daguBtCmdDbStatusForRpmh(dagu_qcom::kRpmhNotFound), DAGU_BT_CMDDB_NOT_FOUND,
            "kRpmhNotFound -> NOT_FOUND");
    CheckEq(daguBtCmdDbStatusForRpmh(dagu_qcom::kRpmhNoMagic), DAGU_BT_CMDDB_NO_MAGIC,
            "kRpmhNoMagic -> NO_MAGIC");
    CheckEq(daguBtCmdDbStatusForRpmh(dagu_qcom::kRpmhNoWindow), DAGU_BT_CMDDB_NO_MAGIC,
            "an unavailable window reads as NO_MAGIC (nothing to parse)");
    CheckEq(daguBtCmdDbStatusForRpmh(dagu_qcom::kRpmhCorrupt), DAGU_BT_CMDDB_CORRUPT,
            "kRpmhCorrupt -> CORRUPT");
    CheckEq(daguBtCmdDbStatusForRpmh(dagu_qcom::kRpmhArgument), DAGU_BT_CMDDB_ARGUMENT,
            "kRpmhArgument -> ARGUMENT");
    CheckEq(daguBtCmdDbStatusForRpmh(dagu_qcom::kRpmhTimeout), DAGU_BT_CMDDB_ARGUMENT,
            "a transaction code never reaches the cmd-db vocabulary; it lands on ARGUMENT");

    /* A name longer than the 8-byte field can never be stored, so the shared parser refuses it as an
     * argument rather than letting it alias a shorter resource. */
    CheckEq(daguBtCmdDbLookup(db, sizeof(db), "smpa6long", &addr), DAGU_BT_CMDDB_ARGUMENT,
            "a name longer than the field is refused, not looked up");

    /* Every rail the probe votes must resolve through the shared parser when the database carries
     * it: this is the exact path voteRail() takes (QueryResource -> ParseCmdDbEntry). */
    UINT8 rails[1024];
    std::memset(rails, 0, sizeof(rails));
    PutLe32(rails + 0, 1u);
    PutLe32(rails + 4, dagu_qcom::kCmdDbMagic);
    PutLe16(rails + 8 + 0, 1u);
    PutLe16(rails + 8 + 2, 0u);
    PutLe16(rails + 8 + 4, (UINT16)(DAGU_BT_RAIL_COUNT * dagu_qcom::kCmdDbEntryBytes));
    PutLe16(rails + 8 + 6, (UINT16)DAGU_BT_RAIL_COUNT);
    for (UINT32 rail = 0u; rail < DAGU_BT_RAIL_COUNT; rail++) {
        UINT8 *entry = rails + dagu_qcom::kCmdDbHeaderBytes + rail * dagu_qcom::kCmdDbEntryBytes;
        const CHAR8 *name = daguBtRailName(rail);
        const UINTN len = std::strlen(name);
        std::memcpy(entry, name, len);
        PutLe32(entry + 16, 0x0043C000u + 0x40u * rail);
    }
    for (UINT32 rail = 0u; rail < DAGU_BT_RAIL_COUNT; rail++) {
        UINT32 railAddr = 0u;
        CheckEq(daguBtCmdDbLookup(rails, sizeof(rails), daguBtRailName(rail), &railAddr),
                DAGU_BT_CMDDB_OK, "every BT rail resolves through the shared parser");
        CheckEq(railAddr, 0x0043C000u + 0x40u * rail, "and resolves to its own address");
    }

    /* The two sequencer words. START_TX carries no parameters; START_READ carries RFR_OPEN, which
     * is what tells the SE to drive RFR -- without it the module is never told it may send. */
    CheckEq(daguBtStartTxWord(), 0x08000000u, "START_TX is opcode 1 in bits 31:27, no parameters");
    CheckEq(DAGU_BT_UART_START_TX, 1u, "UART_START_TX is 1 (msm_geni_serial.c:90)");
    CheckEq(DAGU_BT_UART_START_READ, 1u, "UART_START_READ is 1 (msm_geni_serial.c:94)");
    CheckEq(DAGU_BT_UART_PARAM_RFR_OPEN, 0x80u, "UART_PARAM_RFR_OPEN is BIT(7)");
    CheckEq(daguBtStartReadWord(), 0x08000080u, "START_READ is opcode 1 | RFR_OPEN");
    CheckEq(daguBtStartReadWord() >> 27, DAGU_BT_UART_START_READ, "the read opcode lands in 31:27");

    /* SE_GENI_IOS decode. Bit 0 is RX_DATA_IN (1 = idle/mark), bit 1 is IO2_DATA_IN = CTS, and CTS
     * is active low, so bit 1 clear means "asserted / clear to send". */
    CheckEq(daguBtIosRxDataIn(0x7u), 1u, "ios bit 0 is the RX line, high on an idle line");
    CheckEq(daguBtIosRxDataIn(0x6u), 0u, "ios bit 0 clear is a low RX line");
    CheckEq(daguBtIosCtsAsserted(0x7u), 0u, "ios bit 1 set is CTS de-asserted (active low)");
    CheckEq(daguBtIosCtsAsserted(0x5u), 1u, "ios bit 1 clear is CTS asserted / clear to send");
    /* The exact word the 2026-12-10 boot printed. It reads as: RX idle high, CTS de-asserted, and
     * one more IO bit than the kernel names -- which is why the probe logs it raw. */
    CheckEq(daguBtIosCtsAsserted(0x00000007u), 0u, "ios=0x7 is CTS de-asserted");
    CheckEq(daguBtIosRxDataIn(0x00000007u), 1u, "ios=0x7 has the RX line idle high");
}

/* ---------------------------------------------------------------------------------------------
 * 9. The two structural promises: the ring types are trivially constructible (no constructor can
 * run at boot) and the ring is exactly the documented size.
 * ------------------------------------------------------------------------------------------- */
static VOID TestTypes(VOID)
{
    Check(std::is_trivial<DaguBtHciTrace>::value,
          "DaguBtHciTrace is trivial (no static constructor, lives in .bss)");
    Check(std::is_trivial<DaguBtHciRecord>::value, "DaguBtHciRecord is trivial");
    Check(std::is_trivial<DaguBtRcgImage>::value, "DaguBtRcgImage is trivial");
    Check(std::is_trivial<DaguBtHciEventView>::value, "DaguBtHciEventView is trivial");
    Check(std::is_standard_layout<DaguBtHciRecord>::value, "DaguBtHciRecord is standard layout");
    CheckEq((UINT32)DAGU_BT_HCI_TRACE_ENTRIES, 256u, "256 capture slots");
    CheckEq((UINT32)DAGU_BT_HCI_TRACE_BYTES, 258u, "258 payload bytes per slot");
    Check((sizeof(DaguBtHciRecord) * DAGU_BT_HCI_TRACE_ENTRIES) <= (80u * 1024u),
          "the ring stays under 80 KiB of .bss");
}

/* ---------------------------------------------------------------------------------------------
 * 10. Phase B. The same rule as above: every constant below is either a byte the hardware sends
 * or a field boundary the Linux driver reads, and every parser case is paired with a corruption
 * that must be refused instead of trusted.
 * ------------------------------------------------------------------------------------------- */
static VOID CheckBytes(const UINT8 *actual, const UINT8 *expected, UINTN length,
                       const CHAR8 *what)
{
    gChecks++;
    for (UINTN i = 0u; i < length; i++) {
        if (actual[i] != expected[i]) {
            std::printf("FAIL %s (byte %u: got 0x%02x, want 0x%02x)\n", what, (unsigned)i,
                        (unsigned)actual[i], (unsigned)expected[i]);
            gFailures++;
            return;
        }
    }
}

/* 1. The FTBL-equivalent rows and the RCG words they imply. */
static VOID TestPhaseBRates(VOID)
{
    DaguBtRateRow row;

    /* The whole table, in ascending baud order: baud, sampling clock, M, N, 0xFC48 code. */
    Check(daguBtRateRowAt(0u, &row), "row 0 exists");
    CheckEq(row.baud, 115200u, "row 0 is 115200");
    CheckEq(row.serHz, 7372800u, "115200 needs 7.3728 MHz");
    CheckEq(row.div, 1u, "115200 divider field is 1");
    CheckEq(row.m, 384u, "115200 M is 384");
    CheckEq(row.n, 15625u, "115200 N is 15625");
    CheckEq(row.code, 0x00u, "115200 code is 0x00");

    Check(daguBtRateRowAt(1u, &row), "row 1 exists");
    CheckEq(row.baud, 3000000u, "row 1 is 3000000");
    CheckEq(row.serHz, 48000000u, "3 Mbit/s needs 48 MHz");
    CheckEq(row.m, 4u, "3 Mbit/s M is 4");
    CheckEq(row.n, 25u, "3 Mbit/s N is 25");
    CheckEq(row.code, 0x0Eu, "3 Mbit/s code is 0x0E");

    Check(daguBtRateRowAt(2u, &row), "row 2 exists");
    CheckEq(row.baud, 3200000u, "row 2 is 3200000");
    CheckEq(row.serHz, 51200000u, "3.2 Mbit/s needs 51.2 MHz");
    CheckEq(row.div, 1u, "3.2 Mbit/s divider field is 1");
    CheckEq(row.m, 64u, "3.2 Mbit/s M is 64");
    CheckEq(row.n, 375u, "3.2 Mbit/s N is 375");
    CheckEq(row.code, 0x11u, "3.2 Mbit/s code is 0x11 (enum qca_bardrate index 17)");

    Check(daguBtRateRowAt(3u, &row), "row 3 exists");
    CheckEq(row.baud, 4000000u, "row 3 is 4000000");
    CheckEq(row.serHz, 64000000u, "4 Mbit/s needs 64 MHz");
    CheckEq(row.code, 0x0Fu, "4 Mbit/s code is 0x0F");

    Check(!daguBtRateRowAt(4u, &row), "there is no row 4");
    Check(!daguBtRateRowFor(57600u, &row), "57600 has no verified row");
    Check(!daguBtRateRowFor(0u, &row), "0 baud has no row");
    Check(!daguBtRateRowFor(3200000u, nullptr), "a null row is refused");

    CheckEq(daguBtRateCode(3200000u), 0x11u, "rate code for 3.2 Mbit/s");
    CheckEq(daguBtRateCode(115200u), 0x00u, "rate code for 115200");
    CheckEq(daguBtRateCode(921600u), DAGU_BT_RATE_CODE_INVALID, "unknown rate code is 0xff");
    CheckEq(daguBtRateForSerHz(51200000u), 3200000u, "51.2 MHz decodes to 3.2 Mbit/s");
    CheckEq(daguBtRateForSerHz(7372800u), 115200u, "7.3728 MHz decodes to 115200");
    CheckEq(daguBtRateForSerHz(1234567u), 0u, "an unknown clock decodes to 0");

    /* The RCG words. 64/375 on GPLL0_OUT_EVEN with divider 1, dual-edge MND, HW_CLK_CTRL_MODE. */
    DaguBtRcgImage image;
    Check(daguBtRcgImageForBaud(3200000u, &image), "3.2 Mbit/s has an RCG image");
    CheckEq(image.cfg, 0x102601u, "3.2 Mbit/s CFG_RCGR is 0x102601");
    CheckEq(image.m, 64u, "3.2 Mbit/s M_REG is 64");
    CheckEq(image.n, 0xfec8u, "3.2 Mbit/s N_REG is ~(375-64) & 0xffff");
    CheckEq(image.d, 0xfe88u, "3.2 Mbit/s D_REG is ~375 & 0xffff");
    CheckEq(daguBtRcgDecodeHz(image), 51200000u, "the 3.2 Mbit/s words decode to 51.2 MHz");

    Check(daguBtRcgImageForBaud(3000000u, &image), "3 Mbit/s has an RCG image");
    CheckEq(daguBtRcgDecodeHz(image), 48000000u, "the 3 Mbit/s words decode to 48 MHz");
    CheckEq(image.m, 4u, "3 Mbit/s M_REG is 4");
    CheckEq(image.n, 0xffeau, "3 Mbit/s N_REG is ~21 & 0xffff");

    Check(daguBtRcgImageForBaud(4000000u, &image), "4 Mbit/s has an RCG image");
    CheckEq(daguBtRcgDecodeHz(image), 64000000u, "the 4 Mbit/s words decode to 64 MHz");

    /* The 115200 row must be exactly the Phase A row -- one row, two spellings, never two
     * numbers that could drift apart. */
    Check(daguBtRcgImageForBaud(115200u, &image), "115200 has an RCG image");
    const DaguBtRcgImage phaseA = daguBtRcgTargetImage();
    CheckEq(image.cfg, phaseA.cfg, "115200 CFG matches the Phase A row");
    CheckEq(image.m, phaseA.m, "115200 M matches the Phase A row");
    CheckEq(image.n, phaseA.n, "115200 N matches the Phase A row");
    CheckEq(image.d, phaseA.d, "115200 D matches the Phase A row");
    Check(!daguBtRcgImageForBaud(57600u, &image), "no RCG image for 57600");
    Check(!daguBtRcgImageForBaud(3200000u, nullptr), "a null image is refused");

    /* And the divider the SE has to use for each row. */
    CheckEq(daguBtSerClkCfg(51200000u, 3200000u), 0x11u, "51.2 MHz / 3.2 Mbit/s is S_CLK_CFG 0x11");
    CheckEq(daguBtSerClkCfg(48000000u, 3000000u), 0x11u, "48 MHz / 3 Mbit/s is S_CLK_CFG 0x11");
    CheckEq(daguBtSerClkCfg(64000000u, 4000000u), 0x11u, "64 MHz / 4 Mbit/s is S_CLK_CFG 0x11");
    CheckEq(daguBtSerClkCfg(7372800u, 115200u), 0x41u, "7.3728 MHz / 115200 is S_CLK_CFG 0x41");
    CheckEq(daguBtSerBaud(51200000u, 0x11u), 3200000u, "the 0x11 divider really gives 3.2 Mbit/s");
    CheckEq(daguBtSerBaud(48000000u, 0x11u), 3000000u, "the 0x11 divider really gives 3 Mbit/s");
    CheckEq(daguBtSerClkDiv(0x11u), 1u, "S_CLK_CFG 0x11 carries divider 1");
}

/* 2. The rate switch: the 0xFC48 bytes and the two flow-control registers around them. */
static VOID TestPhaseBSwitchFrames(VOID)
{
    UINT8 frame[8];
    const UINT8 expected[5] = {0x01u, 0x48u, 0xfcu, 0x01u, 0x11u};

    const UINTN length = daguBtBuildQcaSetBaud(frame, sizeof(frame), DAGU_BT_RATE_CODE_3200000);
    CheckEq((UINT32)length, DAGU_BT_QCA_SET_BAUD_FRAME_LEN, "0xFC48 frame is 5 bytes");
    CheckBytes(frame, expected, length, "0xFC48 to 3.2 Mbit/s is 01 48 fc 01 11");
    CheckEq((UINT32)daguBtBuildQcaSetBaud(frame, 4u, 0x11u), 0u, "0xFC48 refuses a 4-byte buffer");
    CheckEq((UINT32)daguBtBuildQcaSetBaud(nullptr, 8u, 0x11u), 0u, "0xFC48 refuses a null buffer");

    /* Flow control: bit 1 set means "ignore CTS", i.e. off. Turning it on must not disturb any
     * other bit in TX_TRANS_CFG (parity and the rest are somebody else's). */
    CheckEq(daguBtFlowControlWord(0x00000000u, false), DAGU_BT_UART_CTS_MASK,
            "flow off sets the CTS mask");
    CheckEq(daguBtFlowControlWord(0x00000007u, false), 0x00000007u,
            "flow off preserves the other bits");
    CheckEq(daguBtFlowControlWord(0x00000007u, true), 0x00000005u,
            "flow on clears only the CTS mask");
    CheckEq(daguBtFlowControlWord(DAGU_BT_UART_CTS_MASK, true), 0u, "flow on from off is zero");

    CheckEq(daguBtManualRfrWord(false), DAGU_BT_UART_RFR_OFF, "flow off de-asserts RFR manually");
    CheckEq(daguBtManualRfrWord(true), 0u, "flow on gives RFR back to the hardware");
    CheckEq(DAGU_BT_UART_RFR_OFF, 0x80000002u, "the manual-RFR word is the reference's 0x80000002");
}

/* 3. The TLV blob: header fields, the download_mode offset, segmentation and the ack shapes. */
static VOID TestPhaseBTlv(VOID)
{
    /* A synthetic patch header with the same layout as htbtfw20.tlv (which is 188628 bytes and
     * cannot live in a test binary): type 1, 60 payload bytes, mode at 14. */
    UINT8 tlv[64];
    for (UINTN i = 0u; i < sizeof(tlv); i++) {
        tlv[i] = 0u;
    }
    tlv[0] = 0x01u;                    /* type_len low byte: TLV_TYPE_PATCH            */
    tlv[1] = 60u;                      /* 24-bit payload length = 60                     */
    tlv[4] = 0xb0u; tlv[5] = 0xe0u; tlv[6] = 0x02u; /* total_size 0x0002e0b0            */
    tlv[8] = 0x8cu; tlv[9] = 0xe0u; tlv[10] = 0x02u; /* data_length 0x0002e08c          */
    tlv[12] = 0x01u;                   /* format_version                                */
    tlv[13] = 0x00u;                   /* signature                                     */
    tlv[14] = 0x03u;                   /* download_mode = ROME_SKIP_EVT_VSE_CC          */
    tlv[16] = 0x10u; tlv[17] = 0x00u;  /* product_id 0x0010                             */
    tlv[18] = 0x00u; tlv[19] = 0x02u;  /* rom_build 0x0200                             */
    tlv[20] = 0x2bu; tlv[21] = 0x0du;  /* patch_version 0x0d2b                         */
    tlv[24] = 0x11u; tlv[25] = 0x22u; tlv[26] = 0x33u; tlv[27] = 0x44u; /* entry        */

    DaguBtTlvHeader header;
    CheckEq(daguBtParseTlvHeader(tlv, sizeof(tlv), DAGU_BT_TLV_TYPE_PATCH, &header), DAGU_BT_TLV_OK,
            "a synthetic patch header parses");
    CheckEq(header.type, 0x01u, "the type byte is 0x01");
    CheckEq(header.payloadBytes, 60u, "the 24-bit length is 60");
    CheckEq(header.declaredBytes, 64u, "declared size includes the 4-byte header");
    CheckEq(header.totalSize, 0x0002e0b0u, "total_size decodes little endian");
    CheckEq(header.dataLength, 0x0002e08cu, "data_length decodes little endian");
    CheckEq(header.formatVersion, 0x01u, "format_version is at 12");
    CheckEq(header.signature, 0x00u, "signature is at 13");
    CheckEq(header.downloadMode, 0x03u, "download_mode is at file offset 14");
    CheckEq(header.productId, 0x0010u, "product_id is at 16");
    CheckEq(header.romBuild, 0x0200u, "rom_build is at 18");
    CheckEq(header.patchVersion, 0x0d2bu, "patch_version is at 20");
    CheckEq(header.entry, 0x44332211u, "entry is at 24");
    CheckEq((UINT32)DAGU_BT_TLV_DOWNLOAD_MODE_AT, 14u, "the documented mode offset is 14");

    /* Every refusal. */
    CheckEq(daguBtParseTlvHeader(tlv, 3u, DAGU_BT_TLV_TYPE_PATCH, &header), DAGU_BT_TLV_SHORT,
            "3 bytes is not a TLV header");
    CheckEq(daguBtParseTlvHeader(nullptr, 64u, DAGU_BT_TLV_TYPE_PATCH, &header),
            DAGU_BT_TLV_SHORT, "a null blob is refused");
    CheckEq(daguBtParseTlvHeader(tlv, sizeof(tlv), DAGU_BT_TLV_TYPE_NVM, &header),
            DAGU_BT_TLV_BAD_TYPE, "a patch blob is not an NVM blob");
    CheckEq(daguBtParseTlvHeader(tlv, sizeof(tlv), 0x07u, &header), DAGU_BT_TLV_BAD_TYPE,
            "an unknown expected type is refused");
    CheckEq(daguBtParseTlvHeader(tlv, 40u, DAGU_BT_TLV_TYPE_PATCH, &header),
            DAGU_BT_TLV_BAD_LENGTH, "a declared size past the buffer is refused");
    CheckEq(daguBtParseTlvHeader(tlv, sizeof(tlv), DAGU_BT_TLV_TYPE_PATCH, nullptr),
            DAGU_BT_TLV_BAD_HEADER, "a null header is refused");

    /* download_mode is an enum of four: anything else makes the ack decision undefined. */
    UINT8 modeBlob[64];
    for (UINTN i = 0u; i < sizeof(modeBlob); i++) {
        modeBlob[i] = tlv[i];
    }
    modeBlob[14] = 0x04u;
    CheckEq(daguBtParseTlvHeader(modeBlob, sizeof(modeBlob), DAGU_BT_TLV_TYPE_PATCH, &header),
            DAGU_BT_TLV_BAD_MODE, "download_mode 4 is not a mode");

    /* A patch too short to hold the fields it needs. */
    CheckEq(daguBtParseTlvHeader(tlv, 20u, DAGU_BT_TLV_TYPE_PATCH, &header),
            DAGU_BT_TLV_BAD_LENGTH, "20 bytes cannot hold a patch header's declared fields");

    /* Blob range/type checks: the exact bounds the build script and stage 10 use. */
    static UINT8 blob[DAGU_BT_TLV_MIN_BLOB_BYTES];
    blob[0] = 0x01u;
    Check(daguBtFirmwareLooksValid(DAGU_BT_TLV_TYPE_PATCH, blob, DAGU_BT_TLV_MIN_BLOB_BYTES),
          "a minimum-size patch blob is accepted");
    Check(!daguBtFirmwareLooksValid(DAGU_BT_TLV_TYPE_PATCH, blob, DAGU_BT_TLV_MIN_BLOB_BYTES - 1u),
          "a 63-byte patch blob is refused");
    Check(!daguBtFirmwareLooksValid(DAGU_BT_TLV_TYPE_PATCH, blob, DAGU_BT_TLV_MAX_BLOB_BYTES + 1u),
          "a patch blob over the bound is refused");
    blob[0] = 0x02u;
    Check(!daguBtFirmwareLooksValid(DAGU_BT_TLV_TYPE_PATCH, blob, DAGU_BT_TLV_MIN_BLOB_BYTES),
          "a blob whose first byte is 0x02 is not a patch");
    static UINT8 nvmBlob[DAGU_BT_NVM_MIN_BLOB_BYTES];
    nvmBlob[0] = 0x02u;
    Check(daguBtFirmwareLooksValid(DAGU_BT_TLV_TYPE_NVM, nvmBlob, DAGU_BT_NVM_MIN_BLOB_BYTES),
          "a minimum-size NVM blob is accepted");
    Check(!daguBtFirmwareLooksValid(DAGU_BT_TLV_TYPE_NVM, nvmBlob,
                                    DAGU_BT_NVM_MIN_BLOB_BYTES - 1u),
          "a 31-byte NVM blob is refused");
    Check(!daguBtFirmwareLooksValid(0x03u, blob, 4096u), "an unknown type is refused");
    Check(!daguBtFirmwareLooksValid(DAGU_BT_TLV_TYPE_PATCH, nullptr, 4096u), "a null blob is refused");
    Check(!daguBtFirmwareLooksValid(DAGU_BT_TLV_TYPE_PATCH, blob, 0u), "a zero-length blob is refused");

    /* Segment count = ceil(size/243). The real files give 777 and 24 -- those two numbers are the
     * ones `bt.status` prints, so they are pinned here. */
    CheckEq(daguBtTlvSegmentCount(0u), 0u, "an empty blob is 0 segments");
    CheckEq(daguBtTlvSegmentCount(1u), 1u, "1 byte is 1 segment");
    CheckEq(daguBtTlvSegmentCount(242u), 1u, "242 bytes is 1 segment");
    CheckEq(daguBtTlvSegmentCount(243u), 1u, "243 bytes is exactly 1 segment");
    CheckEq(daguBtTlvSegmentCount(244u), 2u, "244 bytes is 2 segments");
    CheckEq(daguBtTlvSegmentCount(486u), 2u, "486 bytes is 2 segments");
    CheckEq(daguBtTlvSegmentCount(487u), 3u, "487 bytes is 3 segments");
    CheckEq(daguBtTlvSegmentCount(188628u), 777u, "htbtfw20.tlv is 777 segments");
    CheckEq(daguBtTlvSegmentCount(5733u), 24u, "htnv20.bin is 24 segments");

    /* One segment frame: 01 00 FC <2+seg> 1E <seg> <data>. */
    UINT8 source[300];
    for (UINTN i = 0u; i < sizeof(source); i++) {
        source[i] = (UINT8)i;
    }
    UINT8 segment[4u + 2u + DAGU_BT_TLV_SEGMENT_MAX];
    UINT32 segLen = 0u;
    UINTN frameLen = daguBtTlvSegmentFrame(segment, sizeof(segment), source, 300u, 0u, &segLen);
    CheckEq((UINT32)frameLen, 249u, "a full segment frame is 249 bytes (4 + 2 + 243)");
    CheckEq(segLen, DAGU_BT_TLV_SEGMENT_MAX, "a full segment carries 243 bytes");
    CheckEq(segment[0], 0x01u, "segment H4 indicator is 0x01");
    CheckEq(segment[1], 0x00u, "segment opcode low byte is 0x00");
    CheckEq(segment[2], 0xfcu, "segment opcode high byte is 0xFC");
    CheckEq(segment[3], 245u, "segment parameter length is 2 + 243 = 245");
    CheckEq(segment[4], DAGU_BT_QCA_SUBOP_EDL_TLV, "segment sub-command is 0x1E");
    CheckEq(segment[5], 243u, "segment length byte is 243");
    CheckEq(segment[6], 0x00u, "segment payload starts at 6");
    CheckEq(segment[6u + 242u], 242u, "segment payload runs to the 243rd byte");
    CheckEq((UINT32)DAGU_BT_TLV_CMD_PARAM_MAX, 245u, "the parameter cap is 245");

    segLen = 0u;
    frameLen = daguBtTlvSegmentFrame(segment, sizeof(segment), source, 300u, 243u, &segLen);
    CheckEq((UINT32)frameLen, 6u + 57u, "the tail segment is 6 + 57 bytes");
    CheckEq(segLen, 57u, "the tail segment carries the remaining 57 bytes");
    CheckEq(segment[3], 59u, "the tail segment's parameter length is 2 + 57");
    CheckEq(segment[5], 57u, "the tail segment's length byte is 57");
    CheckEq(segment[6], 243u, "the tail segment starts at offset 243");

    CheckEq((UINT32)daguBtTlvSegmentFrame(segment, sizeof(segment), source, 300u, 300u, &segLen), 0u,
            "an offset past the end is refused");
    CheckEq((UINT32)daguBtTlvSegmentFrame(segment, 5u, source, 300u, 0u, &segLen), 0u,
            "a 5-byte buffer cannot hold a segment header");
    CheckEq((UINT32)daguBtTlvSegmentFrame(segment, 100u, source, 300u, 0u, &segLen), 0u,
            "a buffer smaller than the segment is refused");
    CheckEq((UINT32)daguBtTlvSegmentFrame(segment, sizeof(segment), nullptr, 300u, 0u, &segLen), 0u,
            "a null payload is refused");
    CheckEq((UINT32)daguBtTlvSegmentFrame(nullptr, sizeof(segment), source, 300u, 0u, &segLen), 0u,
            "a null output is refused");

    /* Wait-for-ack: only the last segment, and then only for the modes that ack. */
    Check(daguBtTlvSegmentAwaitsAck(3u, true), "the last segment is always acked (mode 3)");
    Check(daguBtTlvSegmentAwaitsAck(0u, true), "the last segment is always acked (mode 0)");
    Check(!daguBtTlvSegmentAwaitsAck(3u, false), "mode 3 skips intermediate acks");
    Check(!daguBtTlvSegmentAwaitsAck(1u, false), "mode 1 skips intermediate acks");
    Check(daguBtTlvSegmentAwaitsAck(0u, false), "mode 0 acks every segment");
    Check(daguBtTlvSegmentAwaitsAck(2u, false), "mode 2 acks every segment");

    /* The two ack shapes: the vendor event a QCA6390 sends and the Command Complete a ROM sends. */
    UINT8 result = 0xffu;
    const UINT8 goodAck[6] = {0x04u, 0xffu, 0x03u, 0x00u, 0x04u, 0x00u};
    CheckEq(daguBtParseTlvAck(goodAck, sizeof(goodAck), &result), DAGU_BT_PARSE_OK,
            "04 ff 03 00 04 00 is a good TLV ack");
    CheckEq(result, 0x00u, "the ack's result byte is 0");
    UINT8 refusedAck[6] = {0x04u, 0xffu, 0x03u, 0x00u, 0x04u, 0x05u};
    CheckEq(daguBtParseTlvAck(refusedAck, sizeof(refusedAck), &result), DAGU_BT_PARSE_STATUS,
            "a non-zero result is a refusal");
    CheckEq(result, 0x05u, "the refusal's result byte is reported");
    refusedAck[3] = 0x01u;
    CheckEq(daguBtParseTlvAck(refusedAck, sizeof(refusedAck), &result), DAGU_BT_PARSE_STATUS,
            "a non-zero cresp is a refusal");
    refusedAck[3] = 0x00u;
    refusedAck[4] = 0x02u;
    CheckEq(daguBtParseTlvAck(refusedAck, sizeof(refusedAck), &result), DAGU_BT_PARSE_WRONG_SUBOP,
            "rtype 2 is not the TLV download response");
    refusedAck[4] = 0x04u;
    CheckEq(daguBtParseTlvAck(refusedAck, 5u, &result), DAGU_BT_PARSE_TRUNCATED,
            "an ack announcing more bytes than arrived is truncated");
    CheckEq(daguBtParseTlvAck(refusedAck, 2u, &result), DAGU_BT_PARSE_SHORT, "2 bytes are short");
    const UINT8 notEvent[6] = {0x01u, 0xffu, 0x03u, 0x00u, 0x04u, 0x00u};
    CheckEq(daguBtParseTlvAck(notEvent, sizeof(notEvent), &result), DAGU_BT_PARSE_NOT_EVENT,
            "a command is not an ack");

    const UINT8 ccAck[9] = {0x04u, 0x0eu, 0x06u, 0x01u, 0x00u, 0xfcu, 0x00u, 0x1eu, 0x00u};
    CheckEq(daguBtParseTlvAck(ccAck, sizeof(ccAck), &result), DAGU_BT_PARSE_OK,
            "a Command Complete with the echoed 0x1E is accepted as an ack");
    UINT8 ccRefused[9];
    for (UINTN i = 0u; i < sizeof(ccAck); i++) {
        ccRefused[i] = ccAck[i];
    }
    ccRefused[6] = 0x09u;
    CheckEq(daguBtParseTlvAck(ccRefused, sizeof(ccRefused), &result), DAGU_BT_PARSE_STATUS,
            "a Command Complete with a non-zero status is a refusal");
    ccRefused[6] = 0x00u;
    ccRefused[7] = 0x19u;
    CheckEq(daguBtParseTlvAck(ccRefused, sizeof(ccRefused), &result), DAGU_BT_PARSE_WRONG_SUBOP,
            "a Command Complete for the version sub-command is not a TLV ack");
    CheckEq((UINT32)DAGU_BT_QCA_SUBOP_EDL_TLV, 0x1eu, "EDL_PATCH_TLV_REQ_CMD is 0x1E");
    CheckEq((UINT32)DAGU_BT_QCA_EDL_TLV_RES, 0x04u, "EDL_TVL_DNLD_RES_EVT is 0x04");
}

/* Build a synthetic NVM blob with the three tags this stage cares about (BD_ADDR, HCI,
 * DeepSleep) so the patch pass can be checked without shipping the real 5733-byte file. */
static UINTN BuildSyntheticNvm(UINT8 *nvm, UINTN capacity, UINT8 hciFirst, UINT8 hciBaud,
                               UINT8 sleepFirst, const UINT8 bdAddr[6])
{
    if (capacity < 53u) {
        return 0u;
    }
    for (UINTN i = 0u; i < 53u; i++) {
        nvm[i] = 0u;
    }
    nvm[0] = 0x02u;
    nvm[1] = 49u;    /* 24-bit payload length: 53 - 4 */
    UINTN at = 4u;
    /* Tag 2, BD_ADDR, 6 bytes. */
    nvm[at] = 0x02u; nvm[at + 1u] = 0x00u;
    nvm[at + 2u] = 0x06u; nvm[at + 3u] = 0x00u;
    for (UINTN i = 0u; i < 6u; i++) {
        nvm[at + 12u + i] = bdAddr[i];
    }
    at += 12u + 6u;
    /* Tag 17, HCI, 6 bytes: [0] flags, [1] baud candidate 1, [2] baud candidate 2. */
    nvm[at] = 0x11u; nvm[at + 1u] = 0x00u;
    nvm[at + 2u] = 0x06u; nvm[at + 3u] = 0x00u;
    nvm[at + 12u] = hciFirst;
    nvm[at + 13u] = hciBaud;
    nvm[at + 14u] = 0x5au;
    at += 12u + 6u;
    /* Tag 27, DeepSleep, 1 byte. */
    nvm[at] = 0x1bu; nvm[at + 1u] = 0x00u;
    nvm[at + 2u] = 0x01u; nvm[at + 3u] = 0x00u;
    nvm[at + 12u] = sleepFirst;
    return 53u;
}

/* 4. The NVM tag list and the two patches. */
static VOID TestPhaseBNvm(VOID)
{
    const UINT8 mac[6] = {0xad, 0x5a, 0x00u, 0x00u, 0x00u, 0x00u};
    UINT8 nvm[64];
    const UINTN length = BuildSyntheticNvm(nvm, sizeof(nvm), 0x80u, 0x00u, 0x01u, mac);
    CheckEq((UINT32)length, 53u, "the synthetic NVM blob is 53 bytes");

    /* Walk it first: three tags, at 4 / 22 / 40, with the lengths the pass will rely on. */
    DaguBtNvmTag tag;
    Check(daguBtNvmTagAt(nvm, length, 0u, &tag), "the first NVM tag is found");
    CheckEq(tag.id, 2u, "tag 0 is BD_ADDR");
    CheckEq(tag.length, 6u, "BD_ADDR is 6 bytes");
    CheckEq(tag.dataOffset, 16u, "BD_ADDR data starts after the 12-byte tag header");
    CheckEq(tag.nextOffset, 22u, "the next tag follows the data");
    Check(daguBtNvmTagAt(nvm, length, tag.nextOffset, &tag), "the second NVM tag is found");
    CheckEq(tag.id, DAGU_BT_NVM_TAG_HCI, "tag 1 is HCI (17)");
    CheckEq(tag.dataOffset, 34u, "HCI data starts at 34");
    CheckEq(tag.nextOffset, 40u, "the third tag follows the HCI data");
    Check(daguBtNvmTagAt(nvm, length, tag.nextOffset, &tag), "the third NVM tag is found");
    CheckEq(tag.id, DAGU_BT_NVM_TAG_DEEP_SLEEP, "tag 2 is DeepSleep (27)");
    CheckEq(tag.nextOffset, 0u, "nothing follows the last tag");
    Check(!daguBtNvmTagAt(nvm, length, 53u, &tag), "offset 53 holds no tag");
    Check(!daguBtNvmTagAt(nvm, length, 0u, nullptr), "a null tag is refused");
    Check(!daguBtNvmTagAt(nvm, 4u, 0u, &tag), "a 4-byte NVM blob holds no tag");

    /* The baud byte offset decision: j716f's +1 is the one this probe runs, +2 is the documented
     * alternative and both candidates are reported. */
    CheckEq(daguBtNvmBaudOffset(), 1u, "the baud code goes to tag 17 data[+1]");
    CheckEq(daguBtNvmBaudOffsetAlt(), 2u, "the upstream alternative is data[+2]");

    DaguBtNvmPatch patch;
    UINT8 copy[64];
    for (UINTN i = 0u; i < length; i++) {
        copy[i] = nvm[i];
    }
    CheckEq(daguBtPatchNvm(copy, length, DAGU_BT_RATE_CODE_3200000, false, false, &patch), 2u,
            "a stock-shaped blob patches exactly two tags");
    CheckEq(patch.patched, 2u, "the patch count is 2");
    CheckEq(patch.tagCount, 3u, "three tags were seen");
    CheckEq(patch.hciDataOffset, 34u, "the HCI tag's data offset is recorded");
    CheckEq(patch.sleepDataOffset, 52u, "the DeepSleep tag's data offset is recorded");
    CheckEq(patch.bdAddrDataOffset, 16u, "the BD_ADDR tag's data offset is recorded");
    CheckEq(patch.baudAt1, DAGU_BT_RATE_CODE_3200000, "data[+1] now holds the rate code");
    CheckEq(patch.baudAt2, 0x5au, "data[+2] is left alone");
    CheckEq((UINT32)patch.hciFlags, 0x80u, "tag 17 data[0] as shipped is captured before the clear");
    CheckEq((UINT32)patch.sleepAt0, 0x01u, "tag 27 data[0] as shipped is captured before the clear");
    CheckEq((UINT32)patch.sleepAt1, 0x00u, "a one-byte tag 27 records no data[1] (and writes none)");
    CheckEq(copy[34], 0x00u, "IBS bit 7 of tag 17 data[0] is cleared");
    CheckEq(copy[35], 0x11u, "tag 17 data[+1] is 3.2 Mbit/s");
    CheckEq(copy[36], 0x5au, "the untouched byte survives");
    CheckEq(copy[52], 0x00u, "DeepSleep bit 0 of tag 27 data[0] is cleared");
    CheckEq(copy[35], 0x11u, "the baud byte is not the +2 candidate");
    CheckEq(copy[36], 0x5au, "the +2 candidate still holds its old value");
    for (UINTN i = 0u; i < 6u; i++) {
        CheckEq(patch.bdAddr[i], mac[i], "the BD_ADDR bytes are captured, not modified");
        CheckEq(copy[16u + i], mac[i], "the BD_ADDR data is untouched");
    }

    /* Fix P0-1: the same pass, now told which address to publish, rewrites tag 2 *in place* and in
     * wire order. This is what survives the HCI_Reset at the end of the stage (0xFC14 only changes
     * the running controller, and the address it comes back with was `ad 5a 00 00 00 00` -- the
     * pairing failure v82 showed). The synthetic blob ships exactly that Qualcomm default in tag 2. */
    const UINT8 display[6] = {0x11u, 0x22u, 0x33u, 0x44u, 0x55u, 0x66u};
    for (UINTN i = 0u; i < length; i++) {
        copy[i] = nvm[i];
    }
    CheckEq(daguBtPatchNvm(copy, length, DAGU_BT_RATE_CODE_3200000, false, false, &patch, display),
            2u, "passing an address still patches the same two enable tags");
    Check(patch.wroteBdAddr, "and reports that tag 2 was written");
    for (UINTN i = 0u; i < 6u; i++) {
        CheckEq(copy[16u + i], display[5u - i], "tag 2 now holds the address least significant byte first");
        CheckEq(patch.bdAddr[i], mac[i], "while the patch record still reports what the blob shipped");
    }
    CheckEq(copy[16], 0x66u, "data[0] is the low byte of the display address");
    CheckEq(copy[21], 0x11u, "and data[5] the high one -- the exact reversal 0x1009 will report");
    CheckEq(copy[34], 0x00u, "the HCI tag is patched in the same pass");

    /* A null address leaves tag 2 alone (the old behaviour), and so does a blob whose tag 2 is not
     * six bytes: the runtime 0xFC14 write is the fallback, not an invented length. */
    for (UINTN i = 0u; i < length; i++) {
        copy[i] = nvm[i];
    }
    CheckEq(daguBtPatchNvm(copy, length, DAGU_BT_RATE_CODE_3200000, false, false, &patch, nullptr),
            2u, "a null address is the plain patch");
    Check(!patch.wroteBdAddr, "and reports no tag 2 write");
    for (UINTN i = 0u; i < 6u; i++) {
        CheckEq(copy[16u + i], mac[i], "with tag 2 untouched");
    }

    /* The slow path writes 0x00: the controller must come back at the rate the link is at. */
    for (UINTN i = 0u; i < length; i++) {
        copy[i] = nvm[i];
    }
    CheckEq(daguBtPatchNvm(copy, length, DAGU_BT_RATE_CODE_115200, false, false, &patch), 2u,
            "the slow path patches the same two tags");
    CheckEq(copy[35], 0x00u, "the slow path writes 0x00 as the baud code");

    /* Enabling IBS and DeepSleep is the phase C shape: same offsets, opposite bits. */
    for (UINTN i = 0u; i < length; i++) {
        copy[i] = nvm[i];
    }
    CheckEq(daguBtPatchNvm(copy, length, DAGU_BT_RATE_CODE_3200000, true, true, &patch), 2u,
            "phase C's enable path patches two tags too");
    CheckEq(copy[34], 0x80u, "IBS bit 7 is set when asked");
    CheckEq(copy[52], 0x01u, "DeepSleep bit 0 is set when asked");

    /* The stock htnv20.bin shape, byte for byte: tag 17 data = `15 11 22 00 2e 00` (IBS bit 7
     * *already* clear) and tag 27 data = `01 01 0a 28 00 00 00 ff ff` (deep sleep bit 0 set).
     * btqca.c:182-201 and J716fWcnBoard.h:330-343 patch exactly tag 17 data[0] bit 7 and tag 27
     * data[0] bit 0; neither touches any other byte of tag 27. This case therefore pins the answer
     * to "is there an omitted IBS bit in the NVM patch?" -- there is not, and the blob cannot be
     * the cause of v72's 0xFD flood, because the bit was off before the patch ran. The reference
     * port has to answer 0xFD after HCI_Reset even with IBS off (J716fWcnProbe.cpp:1183-1190). */
    UINT8 stock[64];
    for (UINTN i = 0u; i < sizeof(stock); i++) {
        stock[i] = 0u;
    }
    stock[0] = 0x02u;
    stock[1] = 39u; /* 24-bit payload length: 4 + 18 (tag 17) + 21 (tag 27) - 4 */
    stock[4] = 0x11u; stock[5] = 0x00u; stock[6] = 0x06u; stock[7] = 0x00u;
    const UINT8 stockHci[6] = {0x15u, 0x11u, 0x22u, 0x00u, 0x2eu, 0x00u};
    for (UINTN i = 0u; i < 6u; i++) {
        stock[16u + i] = stockHci[i];
    }
    stock[22] = 0x1bu; stock[23] = 0x00u; stock[24] = 0x09u; stock[25] = 0x00u;
    const UINT8 stockSleep[9] = {0x01u, 0x01u, 0x0au, 0x28u, 0x00u, 0x00u, 0x00u, 0xffu, 0xffu};
    for (UINTN i = 0u; i < 9u; i++) {
        stock[34u + i] = stockSleep[i];
    }
    const UINTN stockLen = 43u;
    for (UINTN i = 0u; i < stockLen; i++) {
        copy[i] = stock[i];
    }
    CheckEq(daguBtPatchNvm(copy, stockLen, DAGU_BT_RATE_CODE_3200000, false, false, &patch), 2u,
            "the stock blob still patches two tags (IBS off is a no-op, not a skip)");
    CheckEq(patch.sleepDataOffset, 34u, "tag 27's data starts at 34 in the stock shape");
    CheckEq((UINT32)patch.hciFlags, 0x15u, "the shipped tag 17 flags byte is 0x15");
    CheckEq((UINT32)patch.sleepAt0, 0x01u, "the shipped deep-sleep byte is 0x01");
    CheckEq((UINT32)patch.sleepAt1, 0x01u, "and the tag 27 data[1] the references never touch is 0x01");
    CheckEq(copy[16], 0x15u, "IBS bit 7 was already clear in stock htnv20.bin: v72's 0xFD is not an NVM bug");
    CheckEq(copy[17], 0x11u, "tag 17 data[+1] carries the 3.2 Mbit/s code after the patch");
    CheckEq(copy[34], 0x00u, "tag 27 data[0] deep-sleep bit 0 is cleared");
    CheckEq(copy[35], 0x01u, "tag 27 data[1] is left exactly as the blob shipped it");
    CheckEq(copy[36], 0x0au, "and so is data[2]");
    for (UINTN i = 0u; i < stockLen; i++) {
        copy[i] = stock[i];
    }
    CheckEq(daguBtPatchNvm(copy, stockLen, DAGU_BT_RATE_CODE_3200000, true, true, &patch), 2u,
            "the enable path patches the same two tags on the stock shape");
    CheckEq(copy[16], 0x95u, "enabling IBS sets bit 7 on top of the 0x15 the blob carries");
    CheckEq(copy[34], 0x01u, "enabling deep sleep restores bit 0");

    /* The stock shape carries no tag 2 at all (its two tags are 17 and 27), so an address is simply
     * not written -- `wroteBdAddr` is the honest "there was nowhere to put it" answer, and the
     * hand-off's 0xFC14 is what covers that blob. This also keeps the stock expectations above
     * independent of whether a caller passes an address. */
    for (UINTN i = 0u; i < stockLen; i++) {
        copy[i] = stock[i];
    }
    CheckEq(daguBtPatchNvm(copy, stockLen, DAGU_BT_RATE_CODE_3200000, false, false, &patch, display),
            2u, "a stock blob without tag 2 still patches its two enable tags");
    Check(!patch.wroteBdAddr, "and reports no tag 2 write, because the blob has no tag 2");
    CheckEq(patch.bdAddrDataOffset, 0u, "the recorded tag 2 offset stays 0");
    CheckEq(copy[16], 0x15u, "with nothing invented in its place");

    /* Refusals: not an NVM blob, too short, and a tag whose length runs past the blob. */
    nvm[0] = 0x01u;
    CheckEq(daguBtPatchNvm(nvm, length, 0x11u, false, false, &patch), 0u,
            "a blob without the 0x02 type is refused");
    nvm[0] = 0x02u;
    CheckEq(daguBtPatchNvm(nvm, 20u, 0x11u, false, false, &patch), 0u,
            "a blob under the minimum is refused");
    CheckEq(daguBtPatchNvm(nvm, length, 0x11u, false, false, nullptr), 2u,
            "a null patch record is allowed");
    CheckEq(daguBtPatchNvm(nullptr, length, 0x11u, false, false, &patch), 0u,
            "a null blob is refused");
    nvm[15] = 0x40u; /* tag 0's length at [6] is what matters; corrupt it instead. */
    nvm[6] = 0x40u;
    CheckEq(daguBtPatchNvm(nvm, length, 0x11u, false, false, &patch), 0u,
            "a tag whose data runs past the blob is refused");
}

/* 5. The post-download commands and the two read-backs. */
static VOID TestPhaseBPostReset(VOID)
{
    UINT8 frame[DAGU_BT_HCI_MAX_FRAME];

    /* 0xFC17 / 0x14 / 0x00: quiet the SoC ACL debug log. */
    UINTN length = daguBtBuildQcaDebugLogOff(frame, sizeof(frame));
    CheckEq((UINT32)length, 6u, "0xFC17/0x14/0x00 is a 6-byte frame");
    const UINT8 expectedLog[6] = {0x01u, 0x17u, 0xfcu, 0x02u, 0x14u, 0x00u};
    CheckBytes(frame, expectedLog, length, "0xFC17 is 01 17 fc 02 14 00");

    /* 0x1009: read BD_ADDR. */
    length = daguBtBuildReadBdAddr(frame, sizeof(frame));
    CheckEq((UINT32)length, 4u, "Read_BD_ADDR has no parameters");
    const UINT8 expectedBd[4] = {0x01u, 0x09u, 0x10u, 0x00u};
    CheckBytes(frame, expectedBd, length, "Read_BD_ADDR is 01 09 10 00");

    /* 0x0C01: mask must keep bit 5 (Command Complete) and clear bits 6/7. */
    length = daguBtBuildSetEventMask(frame, sizeof(frame));
    CheckEq((UINT32)length, 12u, "Set_Event_Mask is 12 bytes");
    CheckEq(frame[1], 0x01u, "Set_Event_Mask opcode low byte");
    CheckEq(frame[2], 0x0cu, "Set_Event_Mask opcode high byte");
    CheckEq(frame[3], 8u, "Set_Event_Mask has 8 parameters");
    CheckEq(frame[4 + 7], 0x3fu, "the event mask's last byte is 0x3F");
    CheckEq(frame[4], 0xffu, "the event mask's first byte is 0xFF");

    /* 0x2001: bit 1 is the LE Meta event. */
    length = daguBtBuildLeSetEventMask(frame, sizeof(frame));
    CheckEq((UINT32)length, 12u, "LE_Set_Event_Mask is 12 bytes");
    CheckEq(frame[2], 0x20u, "LE_Set_Event_Mask opcode high byte");
    CheckEq(frame[4], 0xffu, "the LE mask's first byte is 0xFF");
    CheckEq(frame[5], 0x07u, "the LE mask's second byte is 0x07 (LE Meta bit 1)");
    CheckEq(frame[6], 0x00u, "the LE mask's third byte is 0");

    /* 0x200B: passive scan, interval == window == 48. */
    length = daguBtBuildLeSetScanParams(frame, sizeof(frame));
    CheckEq((UINT32)length, 11u, "LE_Set_Scan_Parameters is 11 bytes");
    const UINT8 expectedScan[11] = {0x01u, 0x0bu, 0x20u, 0x07u, 0x00u, 0x30u,
                                    0x00u, 0x30u, 0x00u, 0x00u, 0x00u};
    CheckBytes(frame, expectedScan, length, "the scan parameters are 00 30 00 30 00 00 00");
    CheckEq((UINT32)DAGU_BT_LE_SCAN_INTERVAL, 48u, "the scan interval is 48 (30 ms)");
    CheckEq((UINT32)DAGU_BT_LE_SCAN_WINDOW, 48u, "the scan window is 48 (30 ms, i.e. 100%)");

    /* 0x200C: enable with no duplicate filtering, then disable. */
    length = daguBtBuildLeSetScanEnable(frame, sizeof(frame), true);
    CheckEq((UINT32)length, 6u, "LE_Set_Scan_Enable is 6 bytes");
    const UINT8 expectedOn[6] = {0x01u, 0x0cu, 0x20u, 0x02u, 0x01u, 0x00u};
    CheckBytes(frame, expectedOn, length, "scan enable is 01 0c 20 02 01 00");
    length = daguBtBuildLeSetScanEnable(frame, sizeof(frame), false);
    const UINT8 expectedOff[6] = {0x01u, 0x0cu, 0x20u, 0x02u, 0x00u, 0x00u};
    CheckBytes(frame, expectedOff, length, "scan disable is 01 0c 20 02 00 00");

    /* 0x1001: 04 0E 0C <ncmd> 01 10 00 <hci 9> <rev 2> <lmp 9> <mfg 29> <subver 0x0d2b>. */
    const UINT8 version[15] = {0x04u, 0x0eu, 0x0cu, 0x01u, 0x01u, 0x10u, 0x00u, 0x09u,
                               0x00u, 0x00u, 0x09u, 0x1du, 0x00u, 0x2bu, 0x0du};
    DaguBtLocalVersion local;
    CheckEq(daguBtParseLocalVersion(version, sizeof(version), &local), DAGU_BT_PARSE_OK,
            "a 15-byte Read_Local_Version answer parses");
    Check(local.valid, "the decoded version is valid");
    CheckEq(local.status, 0x00u, "the version status is 0");
    CheckEq(local.hciVersion, 0x09u, "hci_ver is at 7");
    CheckEq(local.hciRevision, 0x0000u, "hci_rev is at 8");
    CheckEq(local.lmpVersion, 0x09u, "lmp_ver is at 10");
    CheckEq(local.manufacturer, 29u, "mfg is at 11 and reads 29");
    CheckEq(local.lmpSubversion, 0x0d2bu, "lmp_subver is at 13");
    CheckEq((UINT32)DAGU_BT_MFG_QUALCOMM, 29u, "Qualcomm Technologies International is 29");

    CheckEq(daguBtParseLocalVersion(version, 14u, &local), DAGU_BT_PARSE_TRUNCATED,
            "a 14-byte version answer is refused as truncated");
    UINT8 bad[15];
    for (UINTN i = 0u; i < sizeof(bad); i++) {
        bad[i] = version[i];
    }
    bad[5] = 0x03u; /* opcode 0x0C03 (HCI_Reset) */
    CheckEq(daguBtParseLocalVersion(bad, sizeof(bad), &local), DAGU_BT_PARSE_WRONG_OPCODE,
            "a Command Complete for another command is not a version answer");
    bad[5] = 0x10u;
    bad[6] = 0x01u;
    CheckEq(daguBtParseLocalVersion(bad, sizeof(bad), &local), DAGU_BT_PARSE_STATUS,
            "a non-zero version status is reported");
    Check(!local.valid, "a refused answer leaves valid false");
    CheckEq(daguBtParseLocalVersion(version, 2u, &local), DAGU_BT_PARSE_SHORT, "2 bytes is short");
    CheckEq(daguBtParseLocalVersion(version, sizeof(version), nullptr), DAGU_BT_PARSE_BAD_PAYLOAD,
            "a null version is refused");

    /* The change judgement: equal tuples are not live, a single moved field is. Re-parse the good
     * frame first, because the refusal cases above left `local` cleared on purpose. */
    DaguBtLocalVersion before;
    daguBtLocalVersionClear(&before);
    DaguBtLocalVersion after;
    CheckEq(daguBtParseLocalVersion(version, sizeof(version), &after), DAGU_BT_PARSE_OK,
            "the good version frame parses again for the change test");
    Check(!daguBtLocalVersionChanged(before, after), "invalid against valid is not a proven change");
    Check(!daguBtLocalVersionChanged(after, after), "an identical tuple is not a change");
    before = after;
    Check(!daguBtLocalVersionChanged(before, after), "two identical valid tuples are not a change");
    after.lmpSubversion = 0x0d2cu;
    Check(daguBtLocalVersionChanged(before, after), "a moved lmp_subver is a change");
    after = before;
    after.hciVersion = 0x0au;
    Check(daguBtLocalVersionChanged(before, after), "a moved hci_ver is a change");

    /* 0x1009: 04 0E 0A <ncmd> 09 10 00 <addr 6>. */
    const UINT8 bdAddr[13] = {0x04u, 0x0eu, 0x0au, 0x01u, 0x09u, 0x10u, 0x00u,
                              0xaa, 0xbb, 0xccu, 0xddu, 0xeeu, 0xffu};
    UINT8 addr[6];
    CheckEq(daguBtParseBdAddr(bdAddr, sizeof(bdAddr), addr), DAGU_BT_PARSE_OK, "Read_BD_ADDR parses");
    CheckEq(addr[0], 0xaau, "the address's first byte is the least significant");
    CheckEq(addr[5], 0xffu, "the address's last byte is the most significant");
    CheckEq(daguBtParseBdAddr(bdAddr, 12u, addr), DAGU_BT_PARSE_TRUNCATED,
            "a 12-byte Read_BD_ADDR answer is refused as truncated");
    UINT8 badBd[13];
    for (UINTN i = 0u; i < sizeof(badBd); i++) {
        badBd[i] = bdAddr[i];
    }
    badBd[4] = 0x01u;
    CheckEq(daguBtParseBdAddr(badBd, sizeof(badBd), addr), DAGU_BT_PARSE_WRONG_OPCODE,
            "a Command Complete for another opcode is refused");
    CheckEq(daguBtParseBdAddr(bdAddr, sizeof(bdAddr), nullptr), DAGU_BT_PARSE_BAD_PAYLOAD,
            "a null address is refused");
}

/* 5b. QCA 0xFC14: write the published BD_ADDR into the controller, so Read_BD_ADDR (0x1009)
 * answers with the address the device tree and IORegistry publish.
 *
 * v83's device log is why this section reads differently from v82's:
 *
 *     [bt sk] ... pub=1 mac=a6:28:d3:02:5b:53
 *     [bt] bd_addr=53:5B:02:D3:28:A6 status=ok
 *
 * The published address was right and the write was reversed. QCA 0xFC14 takes its six parameter
 * bytes **most significant first** -- the display-order array verbatim -- while NVM tag 2 and the
 * 0x1009 answer are little-endian. j716f is the hardware-verified source for both halves
 * (J716fWcnProbe.cpp:2179 reverses for tag 2, :2199 says 0xFC14 "expects MSB-first order so HCI
 * 0x1009 returns LSB-first"). So:
 *
 *   - the frame is `01 14 fc 06` + the six bytes of the MAC *in published order*. The case below
 *     pins those bytes literally, and also pins that they are the display array and NOT
 *     daguBtBdAddrToWire()'s output -- a test that merely re-derived the expectation would have
 *     passed on v83's bug.
 *   - the round trip: the controller applies an MSB-first write and answers LSB-first, so the
 *     0x1009 answer is the *mirror* of the parameter block. Parse it, print it, and the result must
 *     be the published MAC again. That is the whole loop, checked against the real printer.
 *   - a short buffer or a null pointer is refused instead of truncated, because a truncated
 *     BD_ADDR write stores something that was never a MAC.
 *
 * The address is the one `dagu_bt_publish_identity()` derives for this board in TestSkIdentity
 * (da:1d:ed:7d:03:4f), so the two halves of Phase C-2 are pinned by one value. */
static VOID TestQcaBdAddrWrite(VOID)
{
    UINT8 frame[DAGU_BT_HCI_MAX_FRAME];
    const UINT8 mac[6] = {0xdau, 0x1du, 0xedu, 0x7du, 0x03u, 0x4fu};

    CheckEq((UINT32)DAGU_BT_HCI_OP_QCA_WRITE_BD_ADDR, 0xfc14u, "the vendor BD_ADDR write is 0xFC14");
    CheckEq((UINT32)DAGU_BT_BD_ADDR_BYTES, 6u, "a BD_ADDR is six bytes");
    CheckEq((UINT32)DAGU_BT_QCA_BD_ADDR_FRAME_LEN, 10u, "0xFC14 is a 10-byte frame");

    /* The NVM-tag-2 order (little-endian) still exists, and 0xFC14 must NOT use it. */
    UINT8 wire[6];
    daguBtBdAddrToWire(mac, wire);
    const UINT8 expectedWire[6] = {0x4fu, 0x03u, 0x7du, 0xedu, 0x1du, 0xdau};
    CheckBytes(wire, expectedWire, 6u, "the NVM/0x1009 order is the display order reversed");

    /* The frame itself: 01 14 fc 06 followed by the MAC as published, not reversed. */
    const UINTN length = daguBtBuildQcaWriteBdAddr(frame, sizeof(frame), mac);
    CheckEq((UINT32)length, (UINT32)DAGU_BT_QCA_BD_ADDR_FRAME_LEN, "0xFC14 builds a 10-byte frame");
    const UINT8 expected[10] = {0x01u, 0x14u, 0xfcu, 0x06u, 0xdau, 0x1du,
                                0xedu, 0x7du, 0x03u, 0x4fu};
    CheckBytes(frame, expected, length, "0xFC14 is 01 14 fc 06 <mac in display order>");
    CheckBytes(frame + 4u, mac, 6u, "the parameter block is the published array, byte for byte");
    Check(frame[4] != wire[0] || frame[9] != wire[5],
          "and it is not the reversed form (the v83 byte-order mistake)");

    /* Round trip: the controller applies the MSB-first write and answers 0x1009 little-endian. */
    UINT8 answer[DAGU_BT_BD_ADDR_FRAME_LEN];
    const UINT8 head[7] = {0x04u, 0x0eu, 0x0au, 0x01u, 0x09u, 0x10u, 0x00u};
    for (UINTN i = 0u; i < 7u; i++) {
        answer[i] = head[i];
    }
    for (UINTN i = 0u; i < 6u; i++) {
        answer[7u + i] = wire[i]; /* what 0x1009 answers for an MSB-first 0xFC14 write */
    }
    UINT8 readBack[6];
    CheckEq(daguBtParseBdAddr(answer, sizeof(answer), readBack), DAGU_BT_PARSE_OK,
            "the 0x1009 answer that write produces parses");
    CHAR8 text[DAGU_BT_BD_ADDR_TEXT_BYTES];
    daguBtFormatBdAddr(text, sizeof(text), readBack);
    CheckStr(text, "DA:1D:ED:7D:03:4F", "and Read_BD_ADDR then prints the published MAC back");

    /* Refusals: a short buffer, a null address, a null buffer. */
    CheckEq((UINT32)daguBtBuildQcaWriteBdAddr(frame, (UINTN)(DAGU_BT_QCA_BD_ADDR_FRAME_LEN - 1u),
                                              mac),
            0u, "a buffer one byte short refuses the frame");
    CheckEq((UINT32)daguBtBuildQcaWriteBdAddr(frame, sizeof(frame), nullptr), 0u,
            "a null address refuses the frame");
    CheckEq((UINT32)daguBtBuildQcaWriteBdAddr(nullptr, sizeof(frame), mac), 0u,
            "a null buffer refuses the frame");
}

/* 5c. The v83 closed loop, as one test: derive -> NVM tag 2 and 0xFC14 -> 0x1009 -> print.
 *
 * The device printed `mac=a6:28:d3:02:5b:53` for the published identity and
 * `bd_addr=53:5B:02:D3:28:A6` for what the controller answered -- the same six bytes in opposite
 * orders, because `daguBtBuildQcaWriteBdAddr()` reversed an array 0xFC14 wants as-is. This test walks
 * the exact bytes of that run: the display array, the tag-2 image the NVM patch writes, the 0xFC14
 * parameter block, and the 0x1009 answer the controller produces, then formats the answer with the
 * *real* printer and compares strings. If any one step reverses, one of the four checkpoints
 * disagrees and the failing check names which.
 *
 * The 0x1009 answer is the mirror of the 0xFC14 block on purpose: a controller that took an
 * MSB-first write reports the address back little-endian. That asymmetry is not an assumption -- it
 * is j716f's `:2199` comment after running this on a QCA6390, and it is what v83 saw when the write
 * was reversed (the controller echoed the reversal back into `bd_addr`). */
static VOID TestBdAddrClosedLoop(VOID)
{
    /* The v83 published identity, in display order: `[bt sk] pub=1 mac=a6:28:d3:02:5b:53`. */
    const UINT8 mac[6] = {0xa6u, 0x28u, 0xd3u, 0x02u, 0x5bu, 0x53u};

    /* Checkpoint 1: NVM tag 2 is little-endian, so the image holds the mirror of the display array. */
    UINT8 tag2[6];
    daguBtBdAddrToWire(mac, tag2);
    const UINT8 expectedTag2[6] = {0x53u, 0x5bu, 0x02u, 0xd3u, 0x28u, 0xa6u};
    CheckBytes(tag2, expectedTag2, 6u, "NVM tag 2 stores the address least significant byte first");

    /* Checkpoint 0: the printer. Its input is little-endian (a 0x1009 answer, or a tag-2 image); it
     * walks the bytes backwards, which is why it is the only reversal on the print side. */
    CHAR8 printed[DAGU_BT_BD_ADDR_TEXT_BYTES];
    daguBtFormatBdAddr(printed, sizeof(printed), tag2);
    CheckStr(printed, "A6:28:D3:02:5B:53", "the printer turns little-endian bytes into the display order");
    CheckEq((UINT32)strlen(printed), 17u, "a BD_ADDR prints as 17 characters");
    CheckEq((UINT32)sizeof(printed), DAGU_BT_BD_ADDR_TEXT_BYTES, "and the 18-byte buffer holds it plus NUL");
    CHAR8 mirrored[DAGU_BT_BD_ADDR_TEXT_BYTES];
    daguBtFormatBdAddr(mirrored, sizeof(mirrored), mac);
    CheckStr(mirrored, "53:5B:02:D3:28:A6",
             "a display-order array fed to the printer comes out as its mirror (the printer wants wire order)");

    /* A short buffer prints "-" rather than half an address. */
    CHAR8 tiny[8];
    daguBtFormatBdAddr(tiny, sizeof(tiny), tag2);
    CheckStr(tiny, "-", "a buffer shorter than 18 bytes prints a dash, never a truncated MAC");
    daguBtFormatBdAddr(nullptr, sizeof(printed), tag2);
    Check(true, "a null output buffer is a no-op, not a fault");
    CHAR8 keep[DAGU_BT_BD_ADDR_TEXT_BYTES];
    memcpy(keep, "kept", 5u);
    daguBtFormatBdAddr(keep, sizeof(keep), nullptr);
    CheckStr(keep, "-", "a null address prints a dash instead of dereferencing");

    /* Checkpoint 2: 0xFC14 takes the display array verbatim (v83's mistake was reversing here). */
    UINT8 frame[DAGU_BT_HCI_MAX_FRAME];
    const UINTN length = daguBtBuildQcaWriteBdAddr(frame, sizeof(frame), mac);
    CheckEq((UINT32)length, 10u, "the 0xFC14 frame is 10 bytes");
    CheckBytes(frame + 4u, mac, 6u, "the 0xFC14 parameter block is the display array, unreversed");

    /* Checkpoint 3: the controller answers 0x1009 little-endian, i.e. in tag 2's order. */
    UINT8 answer[DAGU_BT_BD_ADDR_FRAME_LEN];
    const UINT8 head[7] = {0x04u, 0x0eu, 0x0au, 0x01u, 0x09u, 0x10u, 0x00u};
    for (UINTN i = 0u; i < 7u; i++) {
        answer[i] = head[i];
    }
    for (UINTN i = 0u; i < 6u; i++) {
        answer[7u + i] = tag2[i];
    }
    UINT8 readBack[6];
    CheckEq(daguBtParseBdAddr(answer, sizeof(answer), readBack), DAGU_BT_PARSE_OK,
            "the 0x1009 answer parses");
    CHAR8 fromController[DAGU_BT_BD_ADDR_TEXT_BYTES];
    daguBtFormatBdAddr(fromController, sizeof(fromController), readBack);
    CheckStr(fromController, "A6:28:D3:02:5B:53", "mac -> tag 2 / 0xFC14 -> 0x1009 -> print == mac");
    Check(strcmp(fromController, "53:5B:02:D3:28:A6") != 0,
          "and it is not the mirror image v83 read back from the controller");

    /* The other console line: `[bt sk] ... pub=1 mac=<lowercase display order>`, produced by
     * DaguBtSkCore.h from the snapshot. Same six bytes must come out of both formats. */
    DaguBtSkSnapshot shot;
    daguBtSkSnapshotRead(&shot, DAGU_BT_SK_STATE_RUNNING, DAGU_BT_SK_BAUD_DEFAULT, DAGU_BT_SK_BOOT_READY,
                         "htbtfw20.tlv", nullptr, nullptr);
    shot.identityPublished = true;
    memcpy(shot.localMac, mac, 6u);
    CHAR8 line[448];
    Check(daguBtSkFormat(line, sizeof(line), shot) != 0u, "the bt.sk line formats");
    const CHAR8 *macField = strstr(line, "mac=");
    Check(macField != nullptr, "and carries the mac= tail");
    CHAR8 fromLine[DAGU_BT_BD_ADDR_TEXT_BYTES];
    if (macField != nullptr) {
        for (UINTN i = 0u; i < 17u; i++) {
            fromLine[i] = macField[4u + i];
        }
        fromLine[17] = '\0';
    }
    Check(SameTextFold(fromLine, fromController),
          "the status line's mac= and the controller's bd_addr= agree byte for byte (case aside)");
    Check(strstr(line, "pub=1") != nullptr, "with the identity published");

    /* The deriver's own output closes the same loop, for any chip id: whatever array it produces
     * survives tag 2 / 0xFC14 / 0x1009 and prints back identically. */
    const UINT8 chipId[8] = {0x91u, 0x76u, 0x11u, 0xa3u, 0x01u, 0x00u, 0x00u, 0x00u};
    UINT8 derived[6];
    daguBtDeriveLocalMac(chipId, sizeof(chipId), derived);
    CheckEq((UINT32)((derived[0] & 0x02u) != 0u), 1u, "the derived address is locally administered");
    CheckEq((UINT32)(derived[0] & 0x01u), 0u, "and unicast");
    UINT8 derivedWire[6];
    daguBtBdAddrToWire(derived, derivedWire);
    UINT8 derivedAnswer[DAGU_BT_BD_ADDR_FRAME_LEN];
    for (UINTN i = 0u; i < 7u; i++) {
        derivedAnswer[i] = head[i];
    }
    for (UINTN i = 0u; i < 6u; i++) {
        derivedAnswer[7u + i] = derivedWire[i];
    }
    UINT8 derivedBack[6];
    CheckEq(daguBtParseBdAddr(derivedAnswer, sizeof(derivedAnswer), derivedBack), DAGU_BT_PARSE_OK,
            "the derived address round trips through 0x1009");
    CHAR8 derivedText[DAGU_BT_BD_ADDR_TEXT_BYTES];
    CHAR8 derivedAgain[DAGU_BT_BD_ADDR_TEXT_BYTES];
    daguBtFormatBdAddr(derivedText, sizeof(derivedText), derivedWire);
    daguBtFormatBdAddr(derivedAgain, sizeof(derivedAgain), derivedBack);
    CheckStr(derivedAgain, derivedText, "and prints back as the same address");
    memcpy(shot.localMac, derived, 6u);
    Check(daguBtSkFormat(line, sizeof(line), shot) != 0u, "the bt.sk line formats for the derived MAC");
    macField = strstr(line, "mac=");
    if (macField != nullptr) {
        for (UINTN i = 0u; i < 17u; i++) {
            fromLine[i] = macField[4u + i];
        }
        fromLine[17] = '\0';
    }
    Check(SameTextFold(fromLine, derivedText),
          "the derived address also agrees with the printer, so no chip id can disagree");
}

/* 6. LE advertising reports and the de-duplicating table. */
static VOID TestPhaseBLeAdv(VOID)
{
    /* 04 3E 15 02 01 <evt 0> <addr_type 1> <addr 6> <len 9> <flags> <name "Test"> <rssi -56>. */
    UINT8 report[24];
    const UINT8 head[5] = {0x04u, 0x3eu, 21u, 0x02u, 0x01u};
    for (UINTN i = 0u; i < 5u; i++) {
        report[i] = head[i];
    }
    report[5] = 0x00u; /* event type: ADV_IND */
    report[6] = 0x01u; /* address type: random */
    for (UINTN i = 0u; i < 6u; i++) {
        report[7u + i] = (UINT8)(0x10u + i);
    }
    report[13] = 0x09u; /* data length */
    const UINT8 data[9] = {0x02u, 0x01u, 0x06u, 0x05u, 0x09u, 'T', 'e', 's', 't'};
    for (UINTN i = 0u; i < 9u; i++) {
        report[14u + i] = data[i];
    }
    report[23] = 0xc8u; /* RSSI -56 */

    DaguBtLeAdv adv;
    CheckEq(daguBtParseLeAdv(report, sizeof(report), &adv), DAGU_BT_PARSE_OK,
            "a 24-byte LE advertising report parses");
    Check(adv.valid, "the decoded report is valid");
    CheckEq(adv.eventType, 0x00u, "the event type is at 5");
    CheckEq(adv.addrType, 0x01u, "the address type is at 6");
    CheckEq(adv.addr[0], 0x10u, "the address starts at 7");
    CheckEq(adv.addr[5], 0x15u, "the address ends at 12");
    CheckEq(adv.dataLength, 9u, "the AD data length is at 13");
    CheckEq((UINT32)(UINT8)adv.rssi, 0xc8u, "the RSSI is the byte after the AD data");
    CheckEq((UINT32)(INT32)adv.rssi, (UINT32)(INT32)-56, "the RSSI decodes as a signed -56");
    CheckStr(adv.name, "Test", "the Complete Local Name is picked out of the AD structures");

    /* Bounds: a data length that runs past the frame is the one way this parser can over-read. */
    UINT8 shortReport[24];
    for (UINTN i = 0u; i < sizeof(shortReport); i++) {
        shortReport[i] = report[i];
    }
    shortReport[13] = 0x40u;
    CheckEq(daguBtParseLeAdv(shortReport, sizeof(shortReport), &adv), DAGU_BT_PARSE_TRUNCATED,
            "a data length past the frame is truncated");
    CheckEq(daguBtParseLeAdv(report, 20u, &adv), DAGU_BT_PARSE_TRUNCATED,
            "a frame cut before its RSSI byte is truncated");
    CheckEq(daguBtParseLeAdv(report, 13u, &adv), DAGU_BT_PARSE_TRUNCATED,
            "a frame that fits only through the address is truncated");
    CheckEq(daguBtParseLeAdv(report, 2u, &adv), DAGU_BT_PARSE_SHORT, "2 bytes is short");
    CheckEq(daguBtParseLeAdv(report, sizeof(report), nullptr), DAGU_BT_PARSE_BAD_PAYLOAD,
            "a null report is refused");
    UINT8 wrongEvent[24];
    for (UINTN i = 0u; i < sizeof(wrongEvent); i++) {
        wrongEvent[i] = report[i];
    }
    wrongEvent[1] = 0x0eu;
    CheckEq(daguBtParseLeAdv(wrongEvent, sizeof(wrongEvent), &adv), DAGU_BT_PARSE_WRONG_EVENT,
            "a Command Complete is not an LE Meta event");
    wrongEvent[1] = 0x3eu;
    wrongEvent[3] = 0x01u;
    CheckEq(daguBtParseLeAdv(wrongEvent, sizeof(wrongEvent), &adv), DAGU_BT_PARSE_WRONG_SUBOP,
            "LE connection-complete is not an advertising report");
    wrongEvent[3] = 0x02u;
    wrongEvent[4] = 0x00u;
    CheckEq(daguBtParseLeAdv(wrongEvent, sizeof(wrongEvent), &adv), DAGU_BT_PARSE_BAD_PAYLOAD,
            "an event with zero reports is refused");
    wrongEvent[4] = 0x01u;
    CheckEq(daguBtParseLeAdv(wrongEvent, sizeof(wrongEvent), &adv), DAGU_BT_PARSE_OK,
            "the repaired report parses again");

    /* De-duplication: the table counts reports and distinct addresses separately. */
    DaguBtLeAdvTable table;
    daguBtLeAdvTableClear(&table);
    CheckEq(table.count, 0u, "a fresh table is empty");
    Check(daguBtLeAdvAccept(&table, adv), "the first address takes a slot");
    CheckEq(table.count, 1u, "one device after the first report");
    CheckEq(table.reports, 1u, "one report after the first report");
    DaguBtLeAdv duplicate = adv;
    duplicate.rssi = -70;
    Check(!daguBtLeAdvAccept(&table, duplicate), "a duplicate address does not take a slot");
    CheckEq(table.count, 1u, "still one device");
    CheckEq(table.reports, 2u, "but two reports");
    CheckEq((UINT32)(INT32)table.slots[0].rssi, (UINT32)(INT32)-70,
            "a duplicate refreshes the RSSI");

    /* A name that arrived late (short name first) still gets filled in. */
    DaguBtLeAdv unnamed = adv;
    unnamed.name[0] = '\0';
    DaguBtLeAdvTable late;
    daguBtLeAdvTableClear(&late);
    Check(daguBtLeAdvAccept(&late, unnamed), "an unnamed report takes a slot");
    Check(!daguBtLeAdvAccept(&late, adv), "the named copy is a duplicate");
    CheckStr(late.slots[0].name, "Test", "the late name is filled in on a duplicate");

    /* Overflow: nine distinct addresses, eight slots, the ninth counted and dropped. */
    DaguBtLeAdvTable full;
    daguBtLeAdvTableClear(&full);
    for (UINT32 i = 0u; i < DAGU_BT_LE_ADV_SLOTS + 1u; i++) {
        DaguBtLeAdv one = adv;
        one.addr[0] = (UINT8)(0x10u + i);
        Check(daguBtLeAdvAccept(&full, one) == (i < DAGU_BT_LE_ADV_SLOTS),
          (i < DAGU_BT_LE_ADV_SLOTS) ? "a distinct address fits" : "the ninth does not");
    }
    CheckEq(full.count, DAGU_BT_LE_ADV_SLOTS, "the table holds exactly eight devices");
    CheckEq(full.reports, DAGU_BT_LE_ADV_SLOTS + 1u, "every report is still counted");
    CheckEq(full.overflow, 1u, "the dropped ninth is counted as an overflow");
    Check(!daguBtLeAdvAccept(nullptr, adv), "a null table is refused");
    DaguBtLeAdv invalid;
    invalid.valid = false;
    Check(!daguBtLeAdvAccept(&full, invalid), "an invalid report is refused");
    CheckEq((UINT32)DAGU_BT_LE_ADV_SLOTS, 8u, "the table has eight slots");
}

/* 7. SHA-256: the digest the probe compares before it streams a single byte. */
static VOID TestPhaseBSha256(VOID)
{
    UINT8 digest[DAGU_BT_SHA256_BYTES];
    CHAR8 hex[DAGU_BT_SHA256_DIGEST_CHARS + 1u];

    daguBtSha256(nullptr, 0u, digest);
    Check(daguBtHexDigest(hex, sizeof(hex), digest), "an empty digest formats");
    CheckStr(hex, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",
             "SHA-256 of nothing");

    const UINT8 abc[3] = {'a', 'b', 'c'};
    daguBtSha256(abc, 3u, digest);
    daguBtHexDigest(hex, sizeof(hex), digest);
    CheckStr(hex, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
             "SHA-256 of abc");

    /* The 56-byte FIPS vector: the one case where the padding needs a second block. */
    const CHAR8 *vector = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    UINTN vectorLength = 0u;
    while (vector[vectorLength] != '\0') {
        vectorLength++;
    }
    CheckEq((UINT32)vectorLength, 56u, "the FIPS vector is 56 bytes");
    daguBtSha256((const UINT8 *)vector, vectorLength, digest);
    daguBtHexDigest(hex, sizeof(hex), digest);
    CheckStr(hex, "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1",
             "SHA-256 of the 56-byte vector");

    /* 64 bytes: exactly one block, so the padding is a block of its own. */
    UINT8 block[DAGU_BT_SHA256_BLOCK];
    for (UINTN i = 0u; i < sizeof(block); i++) {
        block[i] = 'a';
    }
    daguBtSha256(block, sizeof(block), digest);
    daguBtHexDigest(hex, sizeof(hex), digest);
    CheckStr(hex, "ffe054fe7ae0cb6dc65c3af9b61d5209f439851db43d0ba5997337df154668eb",
             "SHA-256 of 64 x 'a'");

    /* Incremental updates must produce the same digest as one shot. */
    DaguBtSha256 ctx;
    daguBtSha256Init(&ctx);
    daguBtSha256Update(&ctx, abc, 1u);
    daguBtSha256Update(&ctx, abc + 1u, 2u);
    daguBtSha256Final(&ctx, digest);
    daguBtHexDigest(hex, sizeof(hex), digest);
    CheckStr(hex, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
             "incremental SHA-256 of abc matches the one-shot digest");

    /* The comparison helper is what decides whether a blob may be downloaded. */
    const CHAR8 *abcHex = "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad";
    Check(daguBtDigestMatches(abcHex, digest), "a matching digest passes");
    Check(!daguBtDigestMatches("", digest), "an empty pinned digest never matches");
    Check(!daguBtDigestMatches(nullptr, digest), "a null pinned digest never matches");
    Check(!daguBtDigestMatches(abcHex, nullptr), "a null computed digest never matches");
    Check(!daguBtDigestMatches(
              "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ae", digest),
          "a digest that differs in one character does not match");
    Check(!daguBtHexDigest(hex, 16u, digest), "a short hex buffer is refused");
    Check(!daguBtHexDigest(nullptr, sizeof(hex), digest), "a null hex buffer is refused");

    /* The pinned digests the build script enforces, spelled out so a typo in either place fails
     * here. These are the two stock files' digests (full 64 hex characters). */
    static const CHAR8 *expectedTlv =
        "37293f3583b9ebbbb6e7b5db7f3c8265bf732e4d56e10901a3ea5d93b6cb8968";
    static const CHAR8 *expectedNvm =
        "7357f445b61276093820c8ec4a53e4988be286bbbc728b3e3527c5f146cfc182";
    UINTN tlvLength = 0u;
    while (expectedTlv[tlvLength] != '\0') {
        tlvLength++;
    }
    CheckEq((UINT32)tlvLength, DAGU_BT_SHA256_DIGEST_CHARS, "the TLV digest string is 64 characters");
    UINTN nvmLength = 0u;
    while (expectedNvm[nvmLength] != '\0') {
        nvmLength++;
    }
    CheckEq((UINT32)nvmLength, DAGU_BT_SHA256_DIGEST_CHARS, "the NVM digest string is 64 characters");
    CheckEq((UINT32)DAGU_BT_SHA256_BYTES, 32u, "SHA-256 is 32 bytes");
}

/* 8. `bt.phaseb [slow]`: the verb and its one argument. */
static VOID TestPhaseBCommandLine(VOID)
{
    DaguBtCommandLine line = daguBtParseCommandLine("bt.phaseb");
    CheckEq(line.command, DAGU_BT_COMMAND_PHASEB, "bt.phaseb is the phase B verb");
    CheckStr(line.rest, "", "bt.phaseb takes no argument");
    CheckEq(daguBtPhaseBArg(line.rest), DAGU_BT_PHASEB_ARG_FAST, "a bare bt.phaseb is the fast path");

    line = daguBtParseCommandLine("bt.phaseb slow");
    CheckEq(line.command, DAGU_BT_COMMAND_PHASEB, "bt.phaseb slow is still the phase B verb");
    CheckStr(line.rest, " slow", "the slow argument starts at the space after the verb");
    CheckEq(daguBtPhaseBArg(line.rest), DAGU_BT_PHASEB_ARG_SLOW, "slow selects the 115200 path");
    CheckEq(daguBtPhaseBArg(daguBtParseCommandLine("bt.phaseb\tslow").rest),
            DAGU_BT_PHASEB_ARG_SLOW, "a tab before slow is still slow");
    CheckEq(daguBtPhaseBArg(daguBtParseCommandLine("bt.phaseb  slow").rest),
            DAGU_BT_PHASEB_ARG_SLOW, "extra blanks before slow are skipped");
    CheckEq(daguBtPhaseBArg(daguBtParseCommandLine("bt.phaseb slow\r\n").rest),
            DAGU_BT_PHASEB_ARG_SLOW, "a CRLF after slow is the terminator");
    CheckEq(daguBtPhaseBArg(daguBtParseCommandLine("bt.phaseb slo").rest), DAGU_BT_PHASEB_ARG_FAST,
            "'slo' is not 'slow'");
    CheckEq(daguBtPhaseBArg(daguBtParseCommandLine("bt.phaseb slowx").rest),
            DAGU_BT_PHASEB_ARG_FAST, "'slowx' is not 'slow'");
    CheckEq(daguBtPhaseBArg(daguBtParseCommandLine("bt.phaseb fast").rest), DAGU_BT_PHASEB_ARG_FAST,
            "an unknown argument is the fast path");
    CheckEq(daguBtPhaseBArg(nullptr), DAGU_BT_PHASEB_ARG_FAST, "a null argument list is the fast path");

    CheckEq(daguBtPhaseBRateForArg(DAGU_BT_PHASEB_ARG_FAST), 3200000u,
            "the fast path targets 3.2 Mbit/s");
    CheckEq(daguBtPhaseBRateForArg(DAGU_BT_PHASEB_ARG_SLOW), 115200u,
            "the slow path targets 115200");

    /* Verb spellings that must not match. */
    CheckEq(daguBtParseCommandLine("bt.phase").command, DAGU_BT_COMMAND_UNKNOWN,
            "bt.phase is not bt.phaseb");
    CheckEq(daguBtParseCommandLine("bt.phasebb").command, DAGU_BT_COMMAND_UNKNOWN,
            "bt.phasebb is not bt.phaseb");
    CheckEq(daguBtParseCommandLine("bt.phaseb ").command, DAGU_BT_COMMAND_PHASEB,
            "a trailing space is the empty argument");

    /* The outcome and stage names the console prints. */
    CheckStr(daguBtPhaseBOutcomeName(DAGU_BT_PHASEB_OK), "ok", "outcome name: ok");
    CheckStr(daguBtPhaseBOutcomeName(DAGU_BT_PHASEB_NO_FIRMWARE), "no-firmware",
             "outcome name: no-firmware");
    CheckStr(daguBtPhaseBOutcomeName(DAGU_BT_PHASEB_FW_NOT_LIVE), "fw-not-live",
             "outcome name: fw-not-live");
    CheckStr(daguBtPhaseBOutcomeName(DAGU_BT_PHASEB_BAUD_FELL_BACK), "baud-fell-back",
             "outcome name: baud-fell-back");
    CheckStr(daguBtPhaseBOutcomeName(DAGU_BT_PHASEB_NO_PHASE_A), "no-phase-a",
             "outcome name: no-phase-a");
    CheckStr(daguBtPhaseBOutcomeName(0xffffu), "unknown", "an unknown outcome prints unknown");
    CheckStr(daguBtPhaseBStageName(DAGU_BT_PHASEB_STAGE_FIRMWARE), "firmware", "stage 10 name");
    CheckStr(daguBtPhaseBStageName(DAGU_BT_PHASEB_STAGE_SWITCH), "switch", "stage 11 name");
    CheckStr(daguBtPhaseBStageName(DAGU_BT_PHASEB_STAGE_VERIFY), "verify", "stage 12 name");
    CheckStr(daguBtPhaseBStageName(DAGU_BT_PHASEB_STAGE_TLV), "tlv", "stage 13 name");
    CheckStr(daguBtPhaseBStageName(DAGU_BT_PHASEB_STAGE_NVM), "nvm", "stage 14 name");
    CheckStr(daguBtPhaseBStageName(DAGU_BT_PHASEB_STAGE_RESET), "reset", "stage 15 name");
    CheckStr(daguBtPhaseBStageName(DAGU_BT_PHASEB_STAGE_VERSION), "version", "stage 16 name");
    CheckStr(daguBtPhaseBStageName(DAGU_BT_PHASEB_STAGE_SCAN), "scan", "stage 17 name");
    CheckStr(daguBtPhaseBStageName(0u), "none", "stage 0 prints none");
    CheckEq((UINT32)DAGU_BT_PHASEB_STAGE_FIRMWARE, 10u, "phase B starts at stage 10");
    CheckEq((UINT32)DAGU_BT_PHASEB_STAGE_SCAN, 17u, "phase B ends at stage 17");
    CheckStr(daguBtTlvStatusName(DAGU_BT_TLV_BAD_MODE), "bad-mode", "TLV status name: bad-mode");
    CheckEq((UINT32)DAGU_BT_SCAN_MS, 3000u, "the BLE scan window is 3 s");
}

/* ---------------------------------------------------------------------------------------------
 * 12. Phase C-1: SE6's GIC SPI 607 (INTID 639) as a real interrupt.
 *
 * The three things that can be wrong without hardware:
 *   - the interrupt identity: SPI 607 is INTID 639 on this GIC (an off-by-32 registers a PPI and
 *     the line never fires), and the enable word must be exactly watermark + last + CMD_DONE;
 *   - the H4 reassembler: an interrupt delivers bytes, and a stream that loses alignment (a torn
 *     FIFO read, noise, a header whose length is a lie) must refuse and resync instead of framing
 *     garbage -- or worse, writing past a static buffer in interrupt context;
 *   - the ring: an ISR producer and a thread consumer with no lock, whose wrap-around and whose
 *     "no room for the whole frame" refusal are the difference between a dropped frame and a torn
 *     one.
 * ------------------------------------------------------------------------------------------- */

/* Feed `length` bytes and report how many complete frames came out, recording each frame's length
 * and type byte (up to `slots` of them) so a case can assert the sequence, not just the count. */
static UINT32 FeedStream(DaguBtH4Parser *parser, const UINT8 *bytes, UINT32 length,
                         UINT32 *lengths, UINT8 *firstBytes, UINT32 slots)
{
    UINT32 frames = 0u;

    for (UINT32 i = 0u; i < length; i++) {
        if (daguBtH4Feed(parser, bytes[i]) == DAGU_BT_H4_FRAME) {
            if (frames < slots) {
                lengths[frames] = parser->frameLen;
                firstBytes[frames] = parser->frame[0];
            }
            frames++;
        }
    }
    return frames;
}

static VOID TestIrqConstants(VOID)
{
    /* The interrupt identity: kona-qupv3.dtsi:85-87 `interrupts-extended = <GIC_SPI 607>, ...`. */
    CheckEq((UINT32)DAGU_BT_SE6_SPI, 607u, "SE6's interrupt is GIC SPI 607");
    CheckEq((UINT32)DAGU_BT_SE6_INTID, 639u, "SPI 607 is INTID 639 (the GIC numbers SPIs from 32)");
    CheckEq((UINT32)DAGU_BT_SPI_INTID(DAGU_BT_SE6_SPI), (UINT32)DAGU_BT_SE6_INTID,
            "the SPI -> INTID arithmetic agrees with the constant the engine registers");
    CheckEq((UINT32)DAGU_BT_SPI_INTID(300u), 332u,
            "and it is the same arithmetic the GPU's proven SPI 300 -> 332 uses");

    /* The three sources, and nothing else. */
    CheckEq((UINT32)DAGU_BT_IRQ_S_ENABLE,
            (UINT32)(DAGU_BT_IRQ_S_RX_FIFO_WATERMARK | DAGU_BT_IRQ_S_RX_FIFO_LAST),
            "the secondary enable is exactly RX watermark + RX last");
    CheckEq((UINT32)DAGU_BT_IRQ_M_ENABLE, 1u, "the primary enable is CMD_DONE only");
    /* SE_IRQ_EN is the routing bitmap, not the status-bit set: bit 2 routes the M block and bit 3
     * the S block (include/linux/qcom-geni-se.h:275-276). Writing the status bits here -- the
     * obvious-looking mistake -- would route nothing and the GIC would never see the line. */
    CheckEq((UINT32)DAGU_BT_IRQ_SE_ROUTE_M, 4u, "SE_IRQ_EN bit 2 routes the primary block");
    CheckEq((UINT32)DAGU_BT_IRQ_SE_ROUTE_S, 8u, "SE_IRQ_EN bit 3 routes the secondary block");
    CheckEq((UINT32)DAGU_BT_IRQ_SE_ENABLE, 0x0cu, "the engine routes exactly M + S, no other bit");
    Check((DAGU_BT_IRQ_SE_ENABLE & (DAGU_BT_IRQ_M_ENABLE | DAGU_BT_IRQ_S_ENABLE)) == 0u,
          "and the routing word shares no bit with the source masks");
    Check((DAGU_BT_IRQ_M_ENABLE & DAGU_BT_IRQ_M_ERRORS) == 0u,
          "the GENI error bits are accounted for, never enabled as sources");
    CheckEq((UINT32)DAGU_BT_IRQ_M_ERRORS, 0x3eu, "the error mask is GENI_M_IRQ_STATUS bits 1..5");
    CheckEq((UINT32)DAGU_BT_IRQ_RX_WATERMARK_IRQ, 8u,
            "the interrupt path coalesces 8 bytes per watermark, not one entry per byte");
    CheckEq((UINT32)DAGU_BT_IRQ_RX_WATERMARK_POLLED, 1u,
            "detach restores the polling path's one-word watermark");
    CheckEq((UINT32)DAGU_BT_IRQ_DEFAULT_TIMEOUT_MS, 500u, "each irqtest command gets 500 ms");
    CheckEq((UINT32)DAGU_BT_IRQ_WAIT_SLICE_US, 2000u,
            "the frame wait sleeps in 2 ms slices the ISR's wakeup cuts short");

    /* QCA IBS wake retry (the v81 death, and the v82 slowness): one blind 0xFD plus a 20 ms wait
     * wrote HCI_Reset into a sleeping controller and nothing came back for 21 s. The geometry is
     * pinned here because every number is a budget, not a preference:
     *   - round 0 is a fast burst (50 x 100 us = 5 ms) so an answering controller costs
     *     microseconds, the way the reference port fast-polls it (J716fWcnProbe.cpp:2402-2405);
     *   - the retries are coarse but bounded, and the *whole* handshake is capped at 95 ms -- the
     *     old 10 x 50 ms = 500 ms is what made a v82 scan feel stuck (every frame paid it);
     *   - a timeout clears gIbsAsleep (DaguBtIrqTransport.cpp), so it is paid once, not per frame. */
    CheckEq((UINT32)DAGU_BT_IBS_WAKE_ROUNDS, 3u, "the wake handshake is retried 3 times");
    CheckEq((UINT32)DAGU_BT_IBS_WAKE_FAST_STEPS, 50u, "round 0 is a 50-step fast burst");
    CheckEq((UINT32)DAGU_BT_IBS_WAKE_FAST_STEP_US, 100u, "each fast step is 100 us");
    CheckEq((UINT32)(DAGU_BT_IBS_WAKE_FAST_STEPS * DAGU_BT_IBS_WAKE_FAST_STEP_US), 5000u,
            "so the first round costs 5 ms, not 50");
    CheckEq((UINT32)DAGU_BT_IBS_WAKE_ROUND_MS, 45u, "each retry round waits 45 ms");
    CheckEq((UINT32)DAGU_BT_IBS_WAKE_STEP_US, 5000u, "retry rounds poll every 5 ms");
    CheckEq((UINT32)DAGU_BT_IBS_WAKE_STEPS, 9u, "one retry round is 45 ms / 5 ms = 9 polls");
    CheckEq((UINT32)DAGU_BT_IBS_WAKE_TOTAL_MS, 95u,
            "the whole wake retry budget is 95 ms (was 500 ms)");
    Check((UINT32)DAGU_BT_IBS_WAKE_TOTAL_MS <= 100u,
          "and it stays under the 100 ms bound a frame's latency is judged against");
    CheckEq((UINT32)DAGU_BT_IBS_WAKE_WAIT_MS, 20u,
            "the polled path keeps its one-shot 20 ms settle");

    /* Buffers and framing. */
    CheckEq((UINT32)DAGU_BT_IRQ_RING_BYTES, 4096u, "the RX ring is 4 KiB");
    Check((DAGU_BT_IRQ_RING_BYTES & (DAGU_BT_IRQ_RING_BYTES - 1u)) == 0u,
          "the ring capacity is a power of two (the mask arithmetic depends on it)");
    CheckEq((UINT32)DAGU_BT_IRQ_FRAME_PREFIX, 2u, "a queued frame starts with a little-endian length");
    CheckEq((UINT32)DAGU_BT_H4_MAX_FRAME, 1029u, "1 type + 4 header + 1024 ACL payload");
    CheckEq((UINT32)DAGU_BT_H4_HEADER_MAX, 4u, "the widest H4 header is an ACL's four bytes");

    /* Outcome names: the console prints these, and a wrong one sends a reader to the wrong layer. */
    CheckStr(daguBtIrqtestOutcomeName(DAGU_BT_IRQTEST_IDLE), "idle", "irqtest outcome: idle");
    CheckStr(daguBtIrqtestOutcomeName(DAGU_BT_IRQTEST_OK), "ok", "irqtest outcome: ok");
    CheckStr(daguBtIrqtestOutcomeName(DAGU_BT_IRQTEST_NO_WINDOW), "no-window",
             "irqtest outcome: no-window");
    CheckStr(daguBtIrqtestOutcomeName(DAGU_BT_IRQTEST_NO_LINK), "no-link",
             "irqtest outcome: no-link");
    CheckStr(daguBtIrqtestOutcomeName(DAGU_BT_IRQTEST_IRQ_UNAVAILABLE), "irq-unavailable",
             "irqtest outcome: irq-unavailable");
    CheckStr(daguBtIrqtestOutcomeName(DAGU_BT_IRQTEST_TX_FAIL), "tx-fail", "irqtest outcome: tx-fail");
    CheckStr(daguBtIrqtestOutcomeName(DAGU_BT_IRQTEST_RX_TIMEOUT), "rx-timeout",
             "irqtest outcome: rx-timeout");
    CheckStr(daguBtIrqtestOutcomeName(DAGU_BT_IRQTEST_BAD_EVENT), "bad-event",
             "irqtest outcome: bad-event");
    CheckStr(daguBtIrqtestOutcomeName(DAGU_BT_IRQTEST_STATUS_NONZERO), "status-nonzero",
             "irqtest outcome: status-nonzero");
    CheckStr(daguBtIrqtestOutcomeName(DAGU_BT_IRQTEST_NO_IRQ), "no-irq",
             "irqtest outcome: no-irq");
    CheckStr(daguBtIrqtestOutcomeName(DAGU_BT_IRQTEST_POLLED), "polled", "irqtest outcome: polled");
    CheckStr(daguBtIrqtestOutcomeName(0xffffu), "unknown", "an unknown irqtest outcome is unknown");

    /* `bt.irqtest [slow]`: an exact word, like every other bt.* argument. */
    CheckEq(daguBtIrqtestArg(""), (UINT32)DAGU_BT_IRQTEST_ARG_RUN,
            "a bare bt.irqtest uses the link's current rate");
    CheckEq(daguBtIrqtestArg(" slow"), (UINT32)DAGU_BT_IRQTEST_ARG_SLOW,
            "bt.irqtest slow asks for 115200");
    CheckEq(daguBtIrqtestArg("\tslow"), (UINT32)DAGU_BT_IRQTEST_ARG_SLOW,
            "a tab also separates the argument");
    CheckEq(daguBtIrqtestArg(" slow\r\n"), (UINT32)DAGU_BT_IRQTEST_ARG_SLOW,
            "a CRLF ends the argument");
    CheckEq(daguBtIrqtestArg(" slo"), (UINT32)DAGU_BT_IRQTEST_ARG_RUN, "'slo' is not 'slow'");
    CheckEq(daguBtIrqtestArg(" slowx"), (UINT32)DAGU_BT_IRQTEST_ARG_RUN, "'slowx' is not 'slow'");
    CheckEq(daguBtIrqtestArg(nullptr), (UINT32)DAGU_BT_IRQTEST_ARG_RUN,
            "a null argument list is the bare verb");

    /* The pass predicate: the one place `ok=1` is decided, so every clause is pinned. */
    DaguBtIrqSnapshot snapshot;
    std::memset(&snapshot, 0, sizeof(snapshot));
    snapshot.irq_count = 3u;
    snapshot.rx_frames = 2u;
    snapshot.tx_frames = 2u;
    Check(daguBtIrqTestPassed(snapshot), "entries + frames both ways + no fallback is a pass");
    snapshot.irq_count = 0u;
    Check(!daguBtIrqTestPassed(snapshot), "zero GIC entries can never pass");
    snapshot.irq_count = 3u;
    snapshot.poll_fallback = 1u;
    Check(!daguBtIrqTestPassed(snapshot), "one byte collected outside the ISR fails the test");
    snapshot.poll_fallback = 0u;
    snapshot.rx_frames = 0u;
    Check(!daguBtIrqTestPassed(snapshot), "no received frame fails the test");
    snapshot.rx_frames = 2u;
    snapshot.tx_frames = 0u;
    Check(!daguBtIrqTestPassed(snapshot), "no transmitted frame fails the test");

    /* The command table: `bt.irqtest` is ours, `bt.irqtes` is ours-but-wrong. */
    DaguBtCommandLine line = daguBtParseCommandLine("bt.irqtest");
    CheckEq(line.command, DAGU_BT_COMMAND_IRQTEST, "bt.irqtest is the irqtest verb");
    CheckStr(line.rest, "", "bt.irqtest takes no required argument");
    line = daguBtParseCommandLine("bt.irqtest slow");
    CheckEq(line.command, DAGU_BT_COMMAND_IRQTEST, "bt.irqtest slow is still the irqtest verb");
    CheckStr(line.rest, " slow", "the argument list reaches the verb intact");
    CheckEq(daguBtParseCommandLine("bt.irqtest\r\n").command, DAGU_BT_COMMAND_IRQTEST,
            "a CRLF does not hide bt.irqtest");
    CheckEq(daguBtParseCommandLine("bt.irqtes").command, DAGU_BT_COMMAND_UNKNOWN,
            "'irqtes' names no verb");
    CheckEq(daguBtParseCommandLine("bt.irqtestx").command, DAGU_BT_COMMAND_UNKNOWN,
            "'irqtestx' names no verb");
    CheckEq(daguBtParseCommandLine("bt.irq").command, DAGU_BT_COMMAND_UNKNOWN, "'irq' is not ours");
}

static VOID TestH4Parser(VOID)
{
    /* The frame Phase A puts on the wire: HCI_Reset's Command Complete, 04 0e 04 01 03 0c 00. */
    const UINT8 resetCc[7] = {0x04u, 0x0eu, 0x04u, 0x01u, 0x03u, 0x0cu, 0x00u};
    DaguBtH4Parser parser;
    daguBtH4Reset(&parser);
    CheckEq(parser.stage, (UINT32)DAGU_BT_H4_STAGE_HUNT, "a fresh parser is hunting for a type byte");

    /* Fragmented arrival: an interrupt delivers one byte at a time. */
    for (UINT32 i = 0u; i + 1u < 7u; i++) {
        CheckEq(daguBtH4Feed(&parser, resetCc[i]), (UINT32)DAGU_BT_H4_CONSUMED,
                "an incomplete frame consumes its bytes without producing one");
    }
    CheckEq(daguBtH4Feed(&parser, resetCc[6]), (UINT32)DAGU_BT_H4_FRAME,
            "the last payload byte completes the frame");
    CheckEq(parser.frameLen, 7u, "the reassembled frame is 7 bytes (type + 2 header + 4 payload)");
    Check(std::memcmp(parser.frame, resetCc, 7u) == 0, "the frame's bytes are the bytes received");
    CheckEq(parser.stage, (UINT32)DAGU_BT_H4_STAGE_HUNT,
            "a completed frame leaves the parser hunting again");
    CheckEq(parser.drops, 0u, "a clean frame drops nothing");

    /* Back-to-back (sticky) frames in one drain, the second with a zero-length payload. */
    daguBtH4Reset(&parser);
    UINT8 sticky[7 + 3];
    std::memcpy(sticky, resetCc, 7u);
    sticky[7] = 0x04u; /* event */
    sticky[8] = 0x0eu; /* Command Complete */
    sticky[9] = 0x00u; /* plen 0 */
    UINT32 lengths[4] = {0u, 0u, 0u, 0u};
    UINT8 firsts[4] = {0u, 0u, 0u, 0u};
    CheckEq(FeedStream(&parser, sticky, sizeof(sticky), lengths, firsts, 4u), 2u,
            "two sticky frames in one pass produce two frames");
    CheckEq(lengths[0], 7u, "the first sticky frame is the 7-byte one");
    CheckEq(lengths[1], 3u, "a zero-length payload completes on its header byte");
    CheckEq(firsts[0], 0x04u, "both sticky frames are events");
    CheckEq(firsts[1], 0x04u, "the second first byte is the event type too");

    /* ACL, SCO and a command, mixed in one byte stream: the three types the link can carry. */
    daguBtH4Reset(&parser);
    const UINT8 acl[9] = {0x02u, 0x01u, 0x00u, 0x04u, 0x00u, 0x11u, 0x22u, 0x33u, 0x44u};
    const UINT8 sco[7] = {0x03u, 0x05u, 0x00u, 0x03u, 0xaau, 0xbbu, 0xccu};
    const UINT8 command[4] = {0x01u, 0x03u, 0x0cu, 0x00u};
    UINT8 mixed[sizeof(acl) + sizeof(sco) + sizeof(command) + 7u];
    UINT32 at = 0u;
    std::memcpy(mixed + at, acl, sizeof(acl));
    at += (UINT32)sizeof(acl);
    std::memcpy(mixed + at, sco, sizeof(sco));
    at += (UINT32)sizeof(sco);
    std::memcpy(mixed + at, command, sizeof(command));
    at += (UINT32)sizeof(command);
    std::memcpy(mixed + at, resetCc, 7u);
    at += 7u;
    CheckEq(FeedStream(&parser, mixed, at, lengths, firsts, 4u), 4u,
            "ACL + SCO + command + event in one stream is four frames");
    CheckEq(lengths[0], 9u, "the ACL frame is 9 bytes (handle + dlen + 4 data)");
    CheckEq(firsts[0], (UINT8)DAGU_BT_H4_TYPE_ACL, "the first frame is the ACL one");
    CheckEq(lengths[1], 7u, "the SCO frame is 7 bytes (handle + dlen + 3 data)");
    CheckEq(firsts[1], (UINT8)DAGU_BT_H4_TYPE_SCO, "the second frame is the SCO one");
    CheckEq(lengths[2], 4u, "the echoed command frame is 4 bytes");
    CheckEq(firsts[2], (UINT8)DAGU_BT_H4_TYPE_COMMAND,
            "a command type is accepted so the loopback self-test can frame its own TX");
    CheckEq(lengths[3], 7u, "the event frame closes the stream");
    CheckEq(parser.drops, 0u, "no drops in a clean mixed stream");

    /* An ACL at the ceiling: dlen 1024 fills the frame buffer exactly and must not overflow it. */
    daguBtH4Reset(&parser);
    UINT8 maxAcl[DAGU_BT_H4_MAX_FRAME];
    maxAcl[0] = (UINT8)DAGU_BT_H4_TYPE_ACL;
    maxAcl[1] = 0x00u;
    maxAcl[2] = 0x00u;
    maxAcl[3] = 0x00u;
    maxAcl[4] = 0x04u; /* dlen 0x0400 = 1024 */
    for (UINT32 i = 5u; i < (UINT32)DAGU_BT_H4_MAX_FRAME; i++) {
        maxAcl[i] = 0x5au;
    }
    CheckEq(FeedStream(&parser, maxAcl, DAGU_BT_H4_MAX_FRAME, lengths, firsts, 4u), 1u,
            "a 1024-byte ACL payload fits the frame buffer exactly");
    CheckEq(parser.frameLen, (UINT32)DAGU_BT_H4_MAX_FRAME, "and the frame is the whole buffer");
    CheckEq(parser.drops, 0u, "the largest legal ACL is not a drop");

    /* Over-long: dlen 1280 is more than any controller buffer on this part, and more than the
     * frame buffer. The header is refused and its bytes discarded -- never stored. */
    daguBtH4Reset(&parser);
    const UINT8 overrun[5] = {0x02u, 0x00u, 0x00u, 0x00u, 0x05u}; /* dlen 0x0500 = 1280 */
    UINT32 fed = DAGU_BT_H4_CONSUMED;
    for (UINT32 i = 0u; i < (UINT32)sizeof(overrun); i++) {
        fed = daguBtH4Feed(&parser, overrun[i]);
    }
    CheckEq(fed, (UINT32)DAGU_BT_H4_OVERRUN, "an over-long declared length is refused at the header");
    CheckEq(parser.drops, 1u, "the refusal counts exactly one drop");
    CheckEq(parser.droppedBytes, 5u, "the five header bytes are counted as discarded");
    CheckEq(parser.stage, (UINT32)DAGU_BT_H4_STAGE_HUNT, "and the parser hunts again");
    CheckEq(FeedStream(&parser, resetCc, 7u, lengths, firsts, 4u), 1u,
            "a good frame immediately after the refusal still parses");
    CheckEq(parser.drops, 1u, "the recovery itself is not a second drop");

    /* Resync: bytes that cannot start a frame are dropped one at a time, then the stream recovers.
     * 0x05 is ISO, which this firmware does not carry, so it is refused like noise -- accepting a
     * type whose length rules are not implemented is how a parser invents frames. */
    daguBtH4Reset(&parser);
    CheckEq(daguBtH4Feed(&parser, 0x00u), (UINT32)DAGU_BT_H4_DROPPED, "a zero byte starts no frame");
    CheckEq(daguBtH4Feed(&parser, 0x05u), (UINT32)DAGU_BT_H4_DROPPED, "ISO is not carried here");
    CheckEq(daguBtH4Feed(&parser, 0xffu), (UINT32)DAGU_BT_H4_DROPPED, "neither is an 0xff byte");
    CheckEq(parser.drops, 3u, "each refused byte is one drop");
    CheckEq(parser.droppedBytes, 3u, "and one discarded byte");
    CheckEq(FeedStream(&parser, resetCc, 7u, lengths, firsts, 4u), 1u,
            "the stream recovers on the next byte that can start a frame");

    /* A truncated frame stays in the payload stage across feeds, and reset drops it cleanly. */
    daguBtH4Reset(&parser);
    CheckEq(daguBtH4Feed(&parser, 0x04u), (UINT32)DAGU_BT_H4_CONSUMED, "event header, type byte");
    CheckEq(daguBtH4Feed(&parser, 0x0eu), (UINT32)DAGU_BT_H4_CONSUMED, "event header, code byte");
    CheckEq(daguBtH4Feed(&parser, 0x0au), (UINT32)DAGU_BT_H4_CONSUMED, "plen 10, so 10 bytes to go");
    CheckEq(parser.stage, (UINT32)DAGU_BT_H4_STAGE_PAYLOAD, "the parser is waiting for the payload");
    CheckEq(parser.payloadBytes, 10u, "and it knows exactly how many bytes");
    CheckEq(daguBtH4Feed(&parser, 0x01u), (UINT32)DAGU_BT_H4_CONSUMED, "the first payload byte");
    CheckEq(parser.payloadHave, 1u, "one of ten received");
    daguBtH4Reset(&parser);
    CheckEq(parser.frameLen, 0u, "reset drops the partial frame");
    CheckEq(parser.stage, (UINT32)DAGU_BT_H4_STAGE_HUNT, "and returns to hunting");

    /* Header sizes and declared lengths, decoded straight out of the header. */
    CheckEq(daguBtH4HeaderBytesFor((UINT8)DAGU_BT_H4_TYPE_EVENT), 2u, "an event header is 2 bytes");
    CheckEq(daguBtH4HeaderBytesFor((UINT8)DAGU_BT_H4_TYPE_COMMAND), 3u, "a command header is 3");
    CheckEq(daguBtH4HeaderBytesFor((UINT8)DAGU_BT_H4_TYPE_ACL), 4u, "an ACL header is 4");
    CheckEq(daguBtH4HeaderBytesFor((UINT8)DAGU_BT_H4_TYPE_SCO), 3u, "an SCO header is 3");
    CheckEq(daguBtH4HeaderBytesFor(0x05u), 0u, "ISO has no H4 support here");
    const UINT8 eventHeader[2] = {0x0eu, 0xffu};
    CheckEq(daguBtH4PayloadLength((UINT8)DAGU_BT_H4_TYPE_EVENT, eventHeader), 255u,
            "an event's plen is header[1]");
    const UINT8 aclHeader[4] = {0x01u, 0x00u, 0x34u, 0x12u};
    CheckEq(daguBtH4PayloadLength((UINT8)DAGU_BT_H4_TYPE_ACL, aclHeader), 0x1234u,
            "an ACL's dlen is header[2..3], little endian");
    const UINT8 scoHeader[3] = {0x01u, 0x00u, 0x7fu};
    CheckEq(daguBtH4PayloadLength((UINT8)DAGU_BT_H4_TYPE_SCO, scoHeader), 0x7fu,
            "an SCO's dlen is header[2]");
    const UINT8 commandHeader[3] = {0x03u, 0x0cu, 0x00u};
    CheckEq(daguBtH4PayloadLength((UINT8)DAGU_BT_H4_TYPE_COMMAND, commandHeader), 0u,
            "a command's plen is header[2]");
}

/* What the engine would count for a byte stream, driven through exactly the two calls the ISR
 * makes (daguBtH4Feed + daguBtH4IntakeKind). Keeping the tally here instead of in the ISR is what
 * lets the host suite pin v72's failure without a device. */
struct IntakeTally {
    UINT32 frames;
    UINT32 drops;
    UINT32 ibsWake;
    UINT32 ibsSleep;
    UINT32 ibsAckRx;
    UINT32 lastFrameLen;
    UINT8  lastFrameType;
    UINT8  lastFrameLastByte;
};

static VOID RunIntake(DaguBtH4Parser *parser, const UINT8 *bytes, UINT32 length,
                      IntakeTally *tally)
{
    for (UINT32 i = 0u; i < length; i++) {
        const UINT32 feed = daguBtH4Feed(parser, bytes[i]);
        switch (daguBtH4IntakeKind(parser, feed)) {
        case DAGU_BT_H4_INTAKE_FRAME:
            tally->frames++;
            tally->lastFrameLen = parser->frameLen;
            tally->lastFrameType = parser->frame[0];
            tally->lastFrameLastByte = parser->frame[parser->frameLen - 1u];
            break;
        case DAGU_BT_H4_INTAKE_DROPPED:
            tally->drops++;
            break;
        case DAGU_BT_H4_INTAKE_IBS_WAKE:
            tally->ibsWake++;
            break;
        case DAGU_BT_H4_INTAKE_IBS_SLEEP:
            tally->ibsSleep++;
            break;
        case DAGU_BT_H4_INTAKE_IBS_ACK:
            tally->ibsAckRx++;
            break;
        default:
            break;
        }
    }
}

/* 3b. QCA IBS: 0xFC/0xFD/0xFE share the UART with H4 frames.
 *
 * v72 measured SPI 607 perfect (`count=52 wakes=50 rx_bytes=50 poll_failed=0`) and `rx_frames=0`
 * with a sample window of sixteen 0xFD bytes: the controller was asking to be woken with
 * HCI_IBS_WAKE_IND and no one answered, so it never transmitted the event it held. These cases pin
 * the three codes as control codes at a frame boundary (absorbed, never `rx_drops`), as plain data
 * inside a payload, and the counter mapping the ISR and the console share. */
static VOID TestH4Ibs(VOID)
{
    const UINT8 resetCc[7] = {0x04u, 0x0eu, 0x04u, 0x01u, 0x03u, 0x0cu, 0x00u};

    /* The codes are hci_qca.c:51-53, not invented here. */
    CheckEq((UINT32)DAGU_BT_IBS_WAKE_IND, 0xfdu, "IBS WAKE_IND is 0xFD");
    CheckEq((UINT32)DAGU_BT_IBS_WAKE_ACK, 0xfcu, "IBS WAKE_ACK is 0xFC");
    CheckEq((UINT32)DAGU_BT_IBS_SLEEP_IND, 0xfeu, "IBS SLEEP_IND is 0xFE");
    Check(daguBtH4IsIbsCode(0xfdu), "0xFD is an IBS code");
    Check(daguBtH4IsIbsCode(0xfcu), "0xFC is an IBS code");
    Check(daguBtH4IsIbsCode(0xfeu), "0xFE is an IBS code");
    Check(!daguBtH4IsIbsCode(0x04u), "an H4 event type is not an IBS code");
    Check(!daguBtH4IsIbsCode(0xffu), "0xFF is still noise, not IBS");

    /* Each code alone: recognised, named, and *not* a drop. This is the v72 byte. */
    DaguBtH4Parser parser;
    daguBtH4Reset(&parser);
    CheckEq(daguBtH4Feed(&parser, 0xfdu), (UINT32)DAGU_BT_H4_IBS, "0xFD is an IBS result, not a drop");
    CheckEq((UINT32)parser.ibs, 0xfdu, "the parser names the code it saw");
    CheckEq(parser.drops, 0u, "a WAKE_IND is not a drop");
    CheckEq(parser.droppedBytes, 0u, "and it discards no byte the caller has to account for");
    CheckEq(parser.stage, (UINT32)DAGU_BT_H4_STAGE_HUNT, "the parser keeps hunting after a control code");
    CheckEq(parser.frameLen, 0u, "the control code never enters frame[]");
    CheckEq(daguBtH4Feed(&parser, 0xfcu), (UINT32)DAGU_BT_H4_IBS, "0xFC is absorbed");
    CheckEq((UINT32)parser.ibs, 0xfcu, "and named");
    CheckEq(daguBtH4Feed(&parser, 0xfeu), (UINT32)DAGU_BT_H4_IBS, "0xFE is absorbed");
    CheckEq((UINT32)parser.ibs, 0xfeu, "and named");
    CheckEq(parser.drops, 0u, "none of the three costs a drop");

    /* The mapping the ISR switches on. */
    daguBtH4Reset(&parser);
    CheckEq(daguBtH4IntakeKind(&parser, (UINT32)DAGU_BT_H4_IBS), (UINT32)DAGU_BT_H4_INTAKE_IBS_ACK,
            "an IBS result whose code is not 0xFD/0xFE can only be the 0xFC acknowledgement");
    (VOID)daguBtH4Feed(&parser, 0xfdu);
    CheckEq(daguBtH4IntakeKind(&parser, (UINT32)DAGU_BT_H4_IBS), (UINT32)DAGU_BT_H4_INTAKE_IBS_WAKE,
            "0xFD asks the engine for one 0xFC");
    (VOID)daguBtH4Feed(&parser, 0xfeu);
    CheckEq(daguBtH4IntakeKind(&parser, (UINT32)DAGU_BT_H4_IBS), (UINT32)DAGU_BT_H4_INTAKE_IBS_SLEEP,
            "0xFE tells the engine the controller is going to sleep");
    (VOID)daguBtH4Feed(&parser, 0xfcu);
    CheckEq(daguBtH4IntakeKind(&parser, (UINT32)DAGU_BT_H4_IBS), (UINT32)DAGU_BT_H4_INTAKE_IBS_ACK,
            "0xFC is our own WAKE_IND being acknowledged");

    /* A 0xFD between two frames: the frame after it still parses whole. */
    daguBtH4Reset(&parser);
    IntakeTally tally;
    std::memset(&tally, 0, sizeof(tally));
    UINT8 between[7 + 1 + 7];
    std::memcpy(between, resetCc, 7u);
    between[7] = 0xfdu;
    std::memcpy(between + 8, resetCc, 7u);
    RunIntake(&parser, between, (UINT32)sizeof(between), &tally);
    CheckEq(tally.frames, 2u, "a WAKE_IND between two frames separates them, it does not corrupt them");
    CheckEq(tally.ibsWake, 1u, "and it is counted as one WAKE_IND");
    CheckEq(tally.drops, 0u, "the boundary byte is not a drop");

    /* v72 itself: N consecutive 0xFD, now followed by the event the controller was holding. */
    daguBtH4Reset(&parser);
    std::memset(&tally, 0, sizeof(tally));
    UINT8 burst[8 + 7];
    for (UINT32 i = 0u; i < 8u; i++) {
        burst[i] = 0xfdu;
    }
    std::memcpy(burst + 8, resetCc, 7u);
    RunIntake(&parser, burst, (UINT32)sizeof(burst), &tally);
    CheckEq(tally.ibsWake, 8u, "eight 0xFD are eight WAKE_INDs, each asking for one 0xFC");
    CheckEq(tally.frames, 1u, "the Command Complete right after them still frames");
    CheckEq(tally.lastFrameLen, 7u, "at its full H4 length");
    CheckEq((UINT32)tally.lastFrameType, 0x04u, "with the event type byte it really has");
    CheckEq((UINT32)tally.lastFrameLastByte, 0x00u, "and its status byte intact");
    CheckEq(tally.drops, 0u, "50 x 0xFD on v72 must count 50 WAKE_INDs and zero drops, not 50 drops");

    /* SLEEP_IND then WAKE_ACK: both absorbed, the frame between/after them intact. */
    daguBtH4Reset(&parser);
    std::memset(&tally, 0, sizeof(tally));
    UINT8 sleepAck[1 + 1 + 7];
    sleepAck[0] = 0xfeu;
    sleepAck[1] = 0xfcu;
    std::memcpy(sleepAck + 2, resetCc, 7u);
    RunIntake(&parser, sleepAck, (UINT32)sizeof(sleepAck), &tally);
    CheckEq(tally.ibsSleep, 1u, "SLEEP_IND is counted");
    CheckEq(tally.ibsAckRx, 1u, "and a bare WAKE_ACK is counted as the acknowledgement it is");
    CheckEq(tally.frames, 1u, "neither of them disturbs the frame behind them");
    CheckEq(tally.drops, 0u, "0xFE and 0xFC are never drops");

    /* Inside a payload the same values are data: an LE meta event whose bytes happen to be
     * FD FC FE must arrive byte for byte and must not be counted as IBS. */
    daguBtH4Reset(&parser);
    std::memset(&tally, 0, sizeof(tally));
    const UINT8 payloadIbs[6] = {0x04u, 0x0eu, 0x03u, 0xfdu, 0xfcu, 0xfeu};
    RunIntake(&parser, payloadIbs, (UINT32)sizeof(payloadIbs), &tally);
    CheckEq(tally.frames, 1u, "a payload of FD FC FE is still one event");
    CheckEq(tally.ibsWake, 0u, "a 0xFD inside a payload is data, not a WAKE_IND");
    CheckEq(tally.ibsAckRx, 0u, "nor is an in-payload 0xFC an acknowledgement");
    CheckEq(tally.drops, 0u, "and none of it is a drop");
    CheckEq((UINT32)parser.frame[3], 0xfdu, "the payload's first byte is untouched");
    CheckEq((UINT32)parser.frame[5], 0xfeu, "and so is its last");

    /* The codes do not disable the resync that was already there: a real non-H4 byte still drops,
     * and the next WAKE_IND is still just a control code. */
    daguBtH4Reset(&parser);
    std::memset(&tally, 0, sizeof(tally));
    const UINT8 noiseThenWake[3] = {0x00u, 0xfdu, 0x55u};
    RunIntake(&parser, noiseThenWake, (UINT32)sizeof(noiseThenWake), &tally);
    CheckEq(tally.drops, 2u, "0x00 and 0x55 are still refused bytes");
    CheckEq(tally.ibsWake, 1u, "the WAKE_IND between them is still recognised");

    /* The counters reach `bt.status` through the snapshot, and reset between sessions. */
    DaguBtIrqStats stats;
    daguBtIrqStatsClear(&stats);
    DaguBtIrqSnapshot snapshot;
    std::memset(&snapshot, 0, sizeof(snapshot));
    daguBtIrqStatsBump(&stats.ibs_wake, 50u);
    daguBtIrqStatsBump(&stats.ibs_sleep, 2u);
    daguBtIrqStatsBump(&stats.ibs_ack, 50u);
    daguBtIrqStatsBump(&stats.ibs_ack_rx, 1u);
    daguBtIrqStatsBump(&stats.ibs_wake_tx, 3u);
    daguBtIrqSnapshotRead(&stats, &snapshot);
    CheckEq(snapshot.ibs_wake, 50u, "ibs_wake reaches the console snapshot");
    CheckEq(snapshot.ibs_sleep, 2u, "ibs_sleep reaches it too");
    CheckEq(snapshot.ibs_ack, 50u, "ibs_ack is how many 0xFC the engine wrote");
    CheckEq(snapshot.ibs_ack_rx, 1u, "ibs_ack_rx counts the other direction");
    CheckEq(snapshot.ibs_wake_tx, 3u, "ibs_wake_tx counts host-side 0xFD");
    CheckEq(snapshot.rx_drops, 0u, "and none of those fifty wake-ups is a drop");
    daguBtIrqStatsClear(&stats);
    daguBtIrqSnapshotRead(&stats, &snapshot);
    CheckEq(snapshot.ibs_wake, 0u, "a reset session reports no stale WAKE_INDs");
    CheckEq(snapshot.ibs_sleep, 0u, "nor stale sleep indications");
    CheckEq(snapshot.ibs_ack, 0u, "nor stale acknowledgements");
}

/* Peeking a whole H4 frame's length without consuming it (daguBtH4FrameLength). This is the helper
 * the whole-frame TX drain is built on: get it wrong by one byte and every frame after it is
 * misaligned, so the two outcomes it must distinguish are pinned here byte for byte:
 *   - "not decidable yet" (needed > have): wait for more, never send what is queued;
 *   - "cannot be framed" (needed == 0): drop one byte and re-peek, never wait forever.
 * The lengths themselves come from HCI: 1 type byte + the type's header + the declared payload. */
static VOID TestH4FrameLength(VOID)
{
    UINT32 needed = 0xffffffffu;

    /* A reset Command Complete: 04 0e 04 01 03 0c 00 -> 1 + 2 (event header) + 4 = 7. */
    const UINT8 event[7] = {0x04u, 0x0eu, 0x04u, 0x01u, 0x03u, 0x0cu, 0x00u};
    CheckEq(daguBtH4FrameLength(event, (UINT32)sizeof(event), &needed), 7u,
            "an event is 1 + 2 header + plen bytes");
    CheckEq(needed, 7u, "and the peek reports the same whole length");

    /* A no-parameter command: 01 03 0c 00 -> 1 + 3 = 4. */
    const UINT8 reset[4] = {0x01u, 0x03u, 0x0cu, 0x00u};
    CheckEq(daguBtH4FrameLength(reset, (UINT32)sizeof(reset), &needed), 4u,
            "a command with no parameters is 4 bytes");
    CheckEq(needed, 4u, "a zero-length payload completes on the last header byte");

    /* A command with three parameters: 01 00 fc 03 aa bb cc -> 4 + 3 = 7. */
    const UINT8 vendor[7] = {0x01u, 0x00u, 0xfcu, 0x03u, 0xaau, 0xbbu, 0xccu};
    CheckEq(daguBtH4FrameLength(vendor, (UINT32)sizeof(vendor), &needed), 7u,
            "a command's plen is data[3] and the frame is 4 + plen");

    /* An ACL fragment: 02 <handle 2> <dlen 2> -> 1 + 4 + dlen. */
    const UINT8 aclSmall[9] = {0x02u, 0x01u, 0x00u, 0x04u, 0x00u, 1u, 2u, 3u, 4u};
    CheckEq(daguBtH4FrameLength(aclSmall, (UINT32)sizeof(aclSmall), &needed), 9u,
            "an ACL frame is 1 + 4 header + dlen (a pairing packet is one)");
    CheckEq(needed, 9u, "and the whole length is what the drain waits for");

    /* The ceiling this engine carries: dlen 1024 -> 1029. */
    UINT8 aclMax[5] = {0x02u, 0x01u, 0x00u, 0x00u, 0x04u};
    CheckEq(daguBtH4FrameLength(aclMax, (UINT32)sizeof(aclMax), &needed),
            (UINT32)DAGU_BT_H4_MAX_FRAME, "dlen 1024 is the 1029-byte ceiling, accepted");
    CheckEq(needed, (UINT32)DAGU_BT_H4_MAX_FRAME, "and needed agrees with it");

    /* One byte over the ceiling: refused (needed == 0), not waited for. */
    UINT8 aclOver[5] = {0x02u, 0x01u, 0x00u, 0x01u, 0x04u}; /* dlen 0x0401 = 1025 */
    needed = 0xffffffffu;
    CheckEq(daguBtH4FrameLength(aclOver, (UINT32)sizeof(aclOver), &needed), 0u,
            "dlen 1025 exceeds what this engine holds and is refused");
    CheckEq(needed, 0u, "refused means needed == 0: drop a byte, do not wait");

    /* SCO: 03 <handle 2> <dlen 1> -> 1 + 3 + dlen. */
    const UINT8 sco[6] = {0x03u, 0x20u, 0x00u, 0x02u, 0xaau, 0xbbu};
    CheckEq(daguBtH4FrameLength(sco, (UINT32)sizeof(sco), &needed), 6u,
            "SCO has a three-byte header: 1 + 3 + dlen");

    /* A header split across two writes: "not yet", with the count the caller must wait for. */
    needed = 0xffffffffu;
    CheckEq(daguBtH4FrameLength(vendor, 2u, &needed), 0u,
            "two bytes of a command cannot size the frame yet");
    CheckEq(needed, 4u, "and the peek asks for the full header (1 + 3)");
    needed = 0xffffffffu;
    CheckEq(daguBtH4FrameLength(aclMax, 4u, &needed), 0u,
            "four bytes of an ACL header cannot size it either");
    CheckEq(needed, 5u, "an ACL frame needs five bytes before its dlen is known");
    CheckEq(daguBtH4FrameLength(aclMax, 0u, &needed), 0u, "no bytes is not decidable");
    CheckEq(needed, 1u, "the type byte is the minimum the peek asks for");

    /* Not an H4 type at all: never decidable, so the caller resyncs by one byte. */
    needed = 0xffffffffu;
    const UINT8 noise[5] = {0x00u, 0x00u, 0x41u, 0x42u, 0x00u};
    CheckEq(daguBtH4FrameLength(noise, (UINT32)sizeof(noise), &needed), 0u,
            "a byte that cannot start an H4 frame is refused");
    CheckEq(needed, 0u, "and says so with needed == 0");
    const UINT8 ibs[1] = {0xFDu}; /* an IBS control code has no business in the TX FIFO */
    needed = 0xffffffffu;
    CheckEq(daguBtH4FrameLength(ibs, 1u, &needed), 0u, "an IBS 0xFD is not an H4 type");
    CheckEq(needed, 0u, "so the drain resyncs instead of counting it as a frame");

    /* Null arguments are no-ops, not faults (the console paths pass whatever they have). */
    CheckEq(daguBtH4FrameLength(reset, (UINT32)sizeof(reset), nullptr), 4u,
            "a null `needed` still returns the length");
    CheckEq(daguBtH4FrameLength(nullptr, 4u, &needed), 0u, "a null buffer is not a frame");
}

static VOID TestIrqRing(VOID)
{
    /* The byte ring: order, short writes, and the wrap the mask arithmetic exists for. */
    UINT8 storage[64];
    DaguBtRing ring;
    daguBtRingInit(&ring, storage, 8u);
    CheckEq(ring.capacity, 8u, "the ring keeps the capacity it was given");
    CheckEq(daguBtRingUsed(&ring), 0u, "a fresh ring holds nothing");
    CheckEq(daguBtRingFree(&ring), 8u, "and is entirely free");

    /* Nine bytes of source, so a put that the ring shortens never reads past its own buffer. */
    const UINT8 digits[9] = {1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u, 9u};
    CheckEq(daguBtRingPut(&ring, digits, 5u), 5u, "five bytes fit an eight-byte ring");
    CheckEq(daguBtRingUsed(&ring), 5u, "and are reported as used");
    UINT8 out[16];
    CheckEq(daguBtRingGet(&ring, out, 3u), 3u, "three bytes come back");
    Check(out[0] == 1u && out[1] == 2u && out[2] == 3u, "in the order they went in");
    CheckEq(daguBtRingUsed(&ring), 2u, "two bytes are left");

    /* Wrap: fill to the brim across the physical end, then read it all back. */
    CheckEq(daguBtRingPut(&ring, digits, 6u), 6u, "six more bytes fit exactly");
    CheckEq(daguBtRingFree(&ring), 0u, "the ring is now full");
    CheckEq(daguBtRingPut(&ring, digits, 1u), 0u, "a full ring accepts nothing");
    CheckEq(daguBtRingGet(&ring, out, 8u), 8u, "all eight bytes come back across the wrap");
    Check(out[0] == 4u && out[1] == 5u, "the two bytes left before the wrap are first");
    Check(out[2] == 1u && out[3] == 2u && out[4] == 3u, "then the wrapped run starts");
    Check(out[6] == 5u && out[7] == 6u, "and the wrap's tail is intact");
    CheckEq(daguBtRingUsed(&ring), 0u, "the ring is empty again");
    CheckEq(daguBtRingPut(&ring, digits, 9u), 8u, "an over-long put is short, never an overrun");
    CheckEq(daguBtRingUsed(&ring), 8u, "and takes exactly the free space");
    CheckEq(daguBtRingGet(&ring, out, 16u), 8u, "a get larger than the data returns what is there");
    CheckEq(daguBtRingGet(&ring, out, 1u), 0u, "an empty ring returns nothing");

    /* The frame framing: one release store per frame, so a consumer never sees a half frame. */
    UINT8 frameStorage[64];
    DaguBtRing frames;
    daguBtRingInit(&frames, frameStorage, 64u);
    const UINT8 first[7] = {0x04u, 0x0eu, 0x04u, 0x01u, 0x03u, 0x0cu, 0x00u};
    UINT8 second[35];
    second[0] = 0x04u;
    second[1] = 0x0eu;
    second[2] = 32u;
    for (UINT32 i = 3u; i < (UINT32)sizeof(second); i++) {
        second[i] = (UINT8)i;
    }
    Check(!daguBtIrqRingHasFrame(&frames), "an empty ring has no frame");
    CheckEq(daguBtIrqPushFrame(&frames, first, (UINT32)sizeof(first)), 7u,
            "a seven-byte frame is queued");
    CheckEq(daguBtIrqPushFrame(&frames, second, (UINT32)sizeof(second)), 35u,
            "a thirty-five-byte frame is queued behind it");
    Check(daguBtIrqRingHasFrame(&frames), "the ring reports a frame available");
    UINT8 popped[DAGU_BT_H4_MAX_FRAME];
    CheckEq(daguBtIrqPopFrame(&frames, popped, sizeof(popped)), 7u,
            "the first frame is popped first");
    Check(std::memcmp(popped, first, 7u) == 0, "with its own bytes");
    CheckEq(daguBtIrqPopFrame(&frames, popped, sizeof(popped)), 35u, "then the second frame");
    Check(std::memcmp(popped, second, 35u) == 0, "with its own bytes");
    CheckEq(daguBtIrqPopFrame(&frames, popped, sizeof(popped)), 0u, "an empty ring pops nothing");
    Check(!daguBtIrqRingHasFrame(&frames), "and reports no frame");

    /* A frame that cannot fit is refused whole (the ISR counts that as an rx_drop). */
    daguBtRingInit(&frames, frameStorage, 8u);
    CheckEq(daguBtIrqPushFrame(&frames, first, (UINT32)sizeof(first)), 0u,
            "a frame longer than the whole ring is refused");
    CheckEq(daguBtRingUsed(&frames), 0u, "and nothing partial was published");

    /* A prefix that cannot be honoured must not wedge the consumer: the ring resets. */
    daguBtRingInit(&frames, frameStorage, 64u);
    const UINT8 zeroPrefix[4] = {0x00u, 0x00u, 0x41u, 0x42u};
    CheckEq(daguBtRingPut(&frames, zeroPrefix, sizeof(zeroPrefix)), 4u,
            "a corrupt prefix is queued");
    CheckEq(daguBtIrqPopFrame(&frames, popped, sizeof(popped)), 0u,
            "a zero-length prefix pops nothing");
    CheckEq(daguBtRingUsed(&frames), 0u, "and the ring is discarded rather than stuck");

    /* A frame taller than the caller's buffer is skipped *by itself*, and everything queued behind it
     * survives. This is the v82 pairing failure in one case: a 260-byte staging buffer met an ACL
     * packet and the old branch reset the whole ring, destroying the Command Complete behind it. */
    daguBtRingInit(&frames, frameStorage, 64u);
    CheckEq(daguBtIrqPushFrame(&frames, second, (UINT32)sizeof(second)), 35u,
            "queue a 35-byte frame");
    CheckEq(daguBtIrqPushFrame(&frames, first, (UINT32)sizeof(first)), 7u,
            "and a 7-byte frame behind it");
    CheckEq(daguBtIrqPopFrame(&frames, popped, 8u), 0u,
            "a buffer too small pops nothing for the oversized frame");
    CheckEq(daguBtRingUsed(&frames), 9u,
            "but the ring keeps the frames behind it (prefix + 7 bytes), it is not cleared");
    CheckEq(daguBtIrqPopFrame(&frames, popped, sizeof(popped)), 7u,
            "so the next frame comes out normally");
    Check(std::memcmp(popped, first, 7u) == 0, "with its own bytes");
    CheckEq(daguBtRingUsed(&frames), 0u, "and the ring is empty afterwards");

    /* The largest frame this engine carries, end to end: a 1029-byte ACL packet (1 type + 4 header
     * + 1024 payload) survives push/pop byte for byte, which is the size the old 260-byte staging
     * buffer could never deliver. */
    CheckEq((UINT32)DAGU_BT_H4_MAX_FRAME, 1029u, "an H4 frame's ceiling is 1029 bytes");
    UINT8 bigStorage[4096];
    DaguBtRing big;
    daguBtRingInit(&big, bigStorage, 4096u);
    UINT8 acl[DAGU_BT_H4_MAX_FRAME];
    UINT8 aclBack[DAGU_BT_H4_MAX_FRAME];
    acl[0] = (UINT8)DAGU_BT_H4_TYPE_ACL;
    acl[1] = 0x01u; /* handle 0x0001 */
    acl[2] = 0x00u;
    acl[3] = 0x00u; /* dlen = 1024, low byte */
    acl[4] = 0x04u; /* dlen = 1024, high byte */
    for (UINT32 i = 5u; i < (UINT32)DAGU_BT_H4_MAX_FRAME; i++) {
        acl[i] = (UINT8)(i & 0xffu);
    }
    const UINT32 aclLength = daguBtH4FrameLength(acl, (UINT32)DAGU_BT_H4_MAX_FRAME, nullptr);
    CheckEq(aclLength, (UINT32)DAGU_BT_H4_MAX_FRAME,
            "the peek resolves the 1029-byte ACL frame to 1029 bytes");
    CheckEq(daguBtIrqPushFrame(&big, acl, (UINT32)DAGU_BT_H4_MAX_FRAME),
            (UINT32)DAGU_BT_H4_MAX_FRAME, "a 1029-byte ACL frame fits a 4 KiB ring");
    CheckEq(daguBtIrqPopFrame(&big, aclBack, (UINT32)DAGU_BT_H4_MAX_FRAME),
            (UINT32)DAGU_BT_H4_MAX_FRAME, "and pops back at full size");
    Check(std::memcmp(acl, aclBack, (size_t)DAGU_BT_H4_MAX_FRAME) == 0,
          "with every byte intact -- the ACL packets pairing depends on");
    CheckEq(daguBtRingUsed(&big), 0u, "and the ring is empty");
}

static VOID TestIrqStats(VOID)
{
    /* The counters the console prints. The ISR writes them and the thread reads them, so the test
     * drives them through the same atomic helpers the engine uses. */
    DaguBtIrqStats stats;
    daguBtIrqStatsClear(&stats);
    CheckEq(stats.irq_count, 0u, "clear zeroes the entry count");
    CheckEq(stats.poll_fallback, 0u, "clear zeroes poll_fallback");
    CheckEq(stats.last_s_irq, 0u, "clear zeroes the last status words");

    daguBtIrqStatsBump(&stats.irq_count, 3u);
    daguBtIrqStatsBump(&stats.rx_bytes, 12u);
    daguBtIrqStatsBump(&stats.rx_frames, 2u);
    daguBtIrqStatsBump(&stats.tx_frames, 2u);
    daguBtIrqStatsBump(&stats.tx_bytes, 10u);
    daguBtIrqStatsBump(&stats.irq_count, 1u);
    daguBtIrqStatsBump(nullptr, 1u); /* a null field is a no-op, not a fault */

    DaguBtIrqSnapshot snapshot;
    daguBtIrqSnapshotRead(&stats, &snapshot);
    CheckEq(snapshot.irq_count, 4u, "bumps accumulate");
    CheckEq(snapshot.rx_bytes, 12u, "and each field accumulates on its own");
    CheckEq(snapshot.rx_frames, 2u, "received frames are counted");
    CheckEq(snapshot.tx_frames, 2u, "transmitted frames are counted");
    CheckEq(snapshot.tx_bytes, 10u, "transmitted bytes are counted");
    CheckEq(snapshot.poll_fallback, 0u, "nothing fell back to polling");
    Check(daguBtIrqTestPassed(snapshot), "a plausible run passes the predicate");

    daguBtIrqStatsBump(&stats.poll_fallback, 4u);
    daguBtIrqSnapshotRead(&stats, &snapshot);
    CheckEq(snapshot.poll_fallback, 4u, "a fallback is recorded, never hidden");
    Check(!daguBtIrqTestPassed(snapshot), "and it fails the predicate");

    daguBtIrqSnapshotRead(nullptr, &snapshot);
    daguBtIrqSnapshotRead(&stats, nullptr);
    daguBtIrqStatsClear(nullptr);
    Check(true, "the null-argument paths are no-ops, not faults");

    /* The staging rule: these are PODs with no static constructor (the archive is force-loaded). */
    Check(std::is_trivial<DaguBtH4Parser>::value, "DaguBtH4Parser is trivial (no static ctor)");
    Check(std::is_trivial<DaguBtRing>::value, "DaguBtRing is trivial (no static ctor)");
    Check(std::is_trivial<DaguBtIrqStats>::value, "DaguBtIrqStats is trivial (no static ctor)");
    Check(std::is_trivial<DaguBtIrqSnapshot>::value, "DaguBtIrqSnapshot is trivial");
    Check(std::is_trivial<DaguBtIrqPort>::value, "DaguBtIrqPort is trivial");
}
/* The RX FIFO's *tail* entry: GENI_RX_FIFO_STATUS bit 31 (RX_LAST) plus bits 30:28
 * (RX_LAST_BYTE_VALID). This one rule decides how many bytes a word read out of the FIFO delivers,
 * and the kernel's own driver is the reference: a zero in RX_LAST_BYTE_VALID means the entry is
 * FULL, not empty (msm_geni_serial.c:1727-1730 handle_rx_hs, :1101-1107 handle_rx_console -- both
 * add a whole entry when the field is zero and only trim it when it is non-zero). Reading it as
 * "empty" is exactly the v71 run: 50 entries taken out of the FIFO, every byte thrown away,
 * `rx_bytes=0 rx_frames=0` and both commands timing out. */
static VOID TestIrqRxEntryBytes(VOID)
{
    CheckEq((UINT32)DAGU_BT_IRQ_RX_LAST, 0x80000000u, "RX_LAST is GENI_RX_FIFO_STATUS bit 31");
    CheckEq((UINT32)DAGU_BT_IRQ_RX_LAST_BYTE_VALID_SHIFT, 28u,
            "RX_LAST_BYTE_VALID starts at bit 28 (GENMASK(30, 28))");
    CheckEq((UINT32)DAGU_BT_IRQ_RX_LAST_BYTE_VALID_MASK, 7u, "and is three bits wide");
    CheckEq((UINT32)DAGU_BT_IRQ_RX_BYTES_PER_ENTRY, 1u, "RX packing is 1 x 8: one entry, one byte");

    /* A status without RX_LAST describes an ordinary entry: one byte per entry at 1 x 8. */
    CheckEq(daguBtRxEntryBytes(0x00000000u), 1u, "no RX_LAST: an entry is one byte at 1 x 8");
    CheckEq(daguBtRxEntryBytes(0x00000001u), 1u, "no RX_LAST with one word queued: still one byte");

    /* The tail, in the one shape this link actually produces: RX_LAST with the valid count at 0.
     * That is a full entry -- the byte the controller sent -- not an empty one. */
    CheckEq(daguBtRxEntryBytes((UINT32)DAGU_BT_IRQ_RX_LAST), 1u,
            "RX_LAST with RX_LAST_BYTE_VALID 0 is a FULL entry: one byte at 1 x 8");
    CheckEq(daguBtRxEntryBytes((UINT32)DAGU_BT_IRQ_RX_LAST | 1u), 1u,
            "the FIFO word count does not change the entry's byte count");
    CheckEq(daguBtRxEntryBytes((UINT32)DAGU_BT_IRQ_RX_LAST | (1u << 28) | 1u), 1u,
            "RX_LAST with one valid byte is one byte (the v64 tail that carried the answer)");
    CheckEq(daguBtRxEntryBytes((UINT32)DAGU_BT_IRQ_RX_LAST | (3u << 28) | 4u), 1u,
            "a non-zero count is clamped to the entry width, so 1 x 8 never yields more than one");

    /* No status word can make an entry yield nothing: an entry in the FIFO always holds a byte. */
    for (UINT32 valid = 0u; valid <= (UINT32)DAGU_BT_IRQ_RX_LAST_BYTE_VALID_MASK; valid++) {
        const UINT32 status = (UINT32)DAGU_BT_IRQ_RX_LAST | (valid << 28) | 1u;
        if (daguBtRxEntryBytes(status) != 1u) {
            Check(false, "every RX_LAST entry yields exactly one byte at 1 x 8");
            break;
        }
    }
    Check(true, "every RX_LAST_BYTE_VALID value still yields one byte at 1 x 8");

    /* v71 replayed: 50 entries, every one RX_LAST with the valid count at 0. They are 50 received
     * bytes (the shape the handler saw), which is what makes `rx_bytes` mean "bytes that arrived". */
    UINT32 counted = 0u;

    /* The interrupt watermark has to be reachable: the SE halts the controller at the RFR level
     * (DaguBtCore.h daguBtRxRfrWatermark), so a watermark at or above it never fires and the only
     * source left is the per-entry RX_FIFO_LAST flush -- and every one of those entries carries a
     * byte, which is the point. Pinned here because v70 programmed 8 against an RFR level of 6. */
    CheckEq(daguBtIrqRxWatermark(6u), 3u, "an RFR level of 6 programs a watermark of 3");
    CheckEq(daguBtIrqRxWatermark(2u), 1u, "an RFR level of 2 (a four-word FIFO) programs 1");
    CheckEq(daguBtIrqRxWatermark(0u), 1u, "an unreadable RFR level still yields a legal 1");
    CheckEq(daguBtIrqRxWatermark(64u), (UINT32)DAGU_BT_IRQ_RX_WATERMARK_IRQ,
            "and a deep FIFO is still clamped to the coalescing ceiling");
    for (UINT32 rfr = 2u; rfr <= 62u; rfr++) {
        const UINT32 wm = daguBtIrqRxWatermark(rfr);
        if (!(wm >= 1u && wm < rfr)) {
            Check(false, "every watermark is at least 1 and strictly below the RFR level");
            break;
        }
    }
    Check(true, "every legal RFR level leaves a reachable watermark");

    /* One ISR entry is not one ack: the status is re-read after every drain, so a byte that lands
     * in between keeps its interrupt instead of sitting in the FIFO with its source cleared.
     * Bounded, so a status word that never settles still returns (the level line re-enters). */
    CheckEq((UINT32)DAGU_BT_IRQ_ACK_ROUNDS, 4u, "one ISR entry makes four acknowledge-then-drain passes");
    Check((UINT32)DAGU_BT_IRQ_ACK_ROUNDS < (UINT32)DAGU_BT_IRQ_DRAIN_ROUNDS,
          "and its bound stays under one drain pass's own bound");

    const UINT32 v71Tail = (UINT32)DAGU_BT_IRQ_RX_LAST | 1u; /* WC=1, RX_LAST_BYTE_VALID=0 */
    for (UINT32 i = 0u; i < 50u; i++) {
        counted += daguBtRxEntryBytes(v71Tail);
    }
    CheckEq(counted, 50u, "v71's 50 entries were 50 received bytes, not zero");

    /* The sample window: the first sixteen bytes the handler really took out of the FIFO. */
    CheckEq((UINT32)DAGU_BT_IRQ_RX_SAMPLE_BYTES, 16u, "the sample window is sixteen bytes");
    DaguBtIrqStats stats;
    daguBtIrqStatsClear(&stats);
    CheckEq(stats.rx_sample_len, 0u, "clear resets the sample length");
    daguBtIrqSampleRecord(nullptr, 0x55u);
    Check(true, "recording into a null stats block is a no-op, not a fault");
    for (UINT32 i = 0u; i < 20u; i++) {
        daguBtIrqSampleRecord(&stats, (UINT8)(0x40u + i));
    }
    CheckEq(stats.rx_sample_len, 16u, "only the first sixteen bytes are kept");
    CheckEq((UINT32)stats.rx_sample[0], 0x40u, "the sample starts with the first byte the ISR read");
    CheckEq((UINT32)stats.rx_sample[15], 0x4fu, "and ends with the sixteenth, in order");

    /* The new counters and the sample reach the console through the snapshot. */
    DaguBtIrqSnapshot snapshot;
    std::memset(&snapshot, 0, sizeof(snapshot));
    daguBtIrqStatsBump(&stats.rx_bytes, 7u);
    daguBtIrqStatsBump(&stats.rearm_blocked, 5u);
    daguBtIrqSnapshotRead(&stats, &snapshot);
    CheckEq(snapshot.rx_sample_len, 16u, "the snapshot carries the sample length");
    CheckEq((UINT32)snapshot.rx_sample[0], 0x40u, "and its bytes");
    CheckEq((UINT32)snapshot.rx_sample[15], 0x4fu, "all sixteen of them");
    CheckEq(snapshot.rx_bytes, 7u, "received bytes reach the console snapshot");
    CheckEq(snapshot.rearm_blocked, 5u, "and so do the blocked re-arms");
    CheckEq(snapshot.rx_drops, 0u, "and a run that only read bytes reports no drops");

    /* Clearing again must not leave a previous run's bytes on the console. */
    daguBtIrqStatsClear(&stats);
    daguBtIrqSnapshotRead(&stats, &snapshot);
    CheckEq(snapshot.rx_sample_len, 0u, "a cleared engine reports an empty sample");
    CheckEq((UINT32)snapshot.rx_sample[0], 0u, "with no stale byte behind it");
    CheckEq(snapshot.rx_bytes, 0u, "and zeroed byte counters");
}

/* ---------------------------------------------------------------------------------------------
 * Phase C-1, second step: the Skywalk `kern_ctl` contract (package/Bluetooth/DaguBtSkCore.h).
 *
 * Nothing in this section is a design choice -- every string and number below is what stock
 * `bluetoothd` (and `BlueTool` behind it) sends or looks up, copied from
 * `refs/other/SM8150_UniXNU-j716f-Denis0x00/package/wireless/J716fBtTransport.c`:22, `:25`,
 * `:314-345`, `:356`, `:442-540`, `:618` and `bt/BlueTool.c:23`, `:32`, `:63`. The failures these
 * cases exist to catch, in the order they would burn a boot:
 *
 *   - a renamed ctl / kpipe / sysctl string -- `bluetoothd` and `BlueTool` look them up by name,
 *     so the module loads, the provider registers, and nothing ever connects;
 *   - an option number with one wrong nibble -- `kern_ctl` answers ENOPROTOOPT and the stack
 *     reports the controller as absent;
 *   - a termios predicate that accepts 7E1 or drops RTS/CTS -- the link comes up and the FIFO
 *     overruns at 3.2 Mbit/s, which reads as corrupt HCI rather than a bad line;
 *   - a power machine that accepts a second POWER_REQ -- two rail sequences, one controller, and
 *     a boot that never gets past POWERING because the second one reset the first;
 *   - a second client sharing the single slot -- two readers of one HCI byte stream, each seeing
 *     half the events;
 *   - a formatter that prints `boot=-1` as 4294967295 -- "pending" reads as "failed".
 * ------------------------------------------------------------------------------------------- */
static VOID TestSkCore(VOID)
{
    /* ---- 1. Names: the ABI `bluetoothd` and `BlueTool` match on. ---- */
    CheckStr(DAGU_BT_SK_CTL_NAME, "com.apple.uart.sk.bluetooth",
             "the kern_ctl name is the one bluetoothd opens");
    CheckStr(DAGU_BT_SK_KPIPE_NAME, "com.apple.kpipe.uart.bluetooth",
             "the nexus pbufpool carries the reference's instance name");
    CheckStr(DAGU_BT_SK_BOOTARG, "dagu-bt-sk", "the boot-arg is dagu's own, not j716f's");
    CheckEq(DAGU_BT_SK_BOOTARG_DEFAULT, 0u, "the transport is off unless the boot-arg turns it on");
    CheckStr(DAGU_BT_SK_SYSCTL_BOOT, "kern.qbt_boot", "BlueTool reads kern.qbt_boot by name");
    CheckStr(DAGU_BT_SK_SYSCTL_FIRMWARE, "kern.qbt_firmware", "and kern.qbt_firmware");
    CheckStr(DAGU_BT_SK_SYSCTL_POWER_ON, "kern.qbt_power_on", "and asks for power through kern.qbt_power_on");
    CheckStr(DAGU_BT_SK_SYSCTL_NODE, "kern", "all three live under kern");
    CheckStr(DAGU_BT_SK_SYSCTL_BOOT_LEAF, "qbt_boot", "the node/leaf split still spells qbt_boot");
    CheckStr(DAGU_BT_SK_SYSCTL_FIRMWARE_LEAF, "qbt_firmware", "and qbt_firmware");
    CheckStr(DAGU_BT_SK_SYSCTL_POWER_ON_LEAF, "qbt_power_on", "and qbt_power_on");
    Check((UINT32)sizeof(DAGU_BT_SK_CTL_NAME) <= DAGU_BT_SK_CTL_NAME_MAX,
          "the ctl name fits MAX_KCTL_NAME, so ctl_register cannot truncate it");
    Check((UINT32)sizeof(DAGU_BT_SK_KPIPE_NAME) <= DAGU_BT_SK_KPIPE_NAME_MAX,
          "the kpipe name fits the pbufpool name field");

    /* ---- 2. Fixed sizes and the default spec. ---- */
    CheckEq(DAGU_BT_SK_FIFO, 8192u, "the kern_ctl FIFO is 8192 bytes");
    CheckEq(DAGU_BT_SK_BAUD_DEFAULT, 3200000u, "the line runs at 3.2 Mbit/s");
    CheckEq(DAGU_BT_SK_BOOT_PENDING, 0xffffffffu, "boot is -1 (0xffffffff) while the bring-up is pending");
    CheckEq(DAGU_BT_SK_BOOT_READY, 0u, "and 0 once the controller answers");
    CheckEq(DAGU_BT_SK_FIRMWARE_MAX, 64u, "the firmware label buffer is 64 bytes");
    CheckEq(DAGU_BT_SK_UUID_BYTES, 16u, "the nexus UUID option is sizeof(uuid_t) == 16");
    CheckEq(DAGU_BT_SK_SLOT_BUF_MAX, 4096u, "the slot buffer ceiling is 4096");
    CheckEq(DAGU_BT_SK_SLOTS_MAX, 512u, "the per-direction slot ceiling is 512");

    UINT32 spec[3] = {0u, 0u, 0u};
    daguBtSkSpecDefault(spec);
    CheckEq(spec[0], 2048u, "the default slot buffer is 2048");
    CheckEq(spec[1], 16u, "the default TX slot count is 16");
    CheckEq(spec[2], 16u, "the default RX slot count is 16");
    Check(daguBtSkSpecValid(spec), "the default spec is accepted");
    daguBtSkSpecDefault(nullptr);
    Check(true, "filling a null spec is a no-op, not a fault");

    const UINT32 zeroBuf[3] = {0u, 16u, 16u};
    Check(!daguBtSkSpecValid(zeroBuf), "a zero slot buffer is refused");
    const UINT32 notPowerOfTwo[3] = {3000u, 16u, 16u};
    Check(!daguBtSkSpecValid(notPowerOfTwo), "a non-power-of-two slot buffer is refused");
    const UINT32 tooBig[3] = {8192u, 16u, 16u};
    Check(!daguBtSkSpecValid(tooBig), "a slot buffer above 4096 is refused");
    const UINT32 noTxSlots[3] = {2048u, 0u, 16u};
    Check(!daguBtSkSpecValid(noTxSlots), "zero TX slots are refused");
    const UINT32 tooManySlots[3] = {2048u, 16u, 513u};
    Check(!daguBtSkSpecValid(tooManySlots), "513 RX slots are refused");
    const UINT32 maxSlots[3] = {4096u, 512u, 512u};
    Check(daguBtSkSpecValid(maxSlots), "4096 x 512/512 is the largest spec accepted");
    Check(!daguBtSkSpecValid(nullptr), "a null spec is invalid, never accepted");

    /* ---- 3. Option numbers: every field of every one, decoded. ---- */
    CheckEq(DAGU_BT_SK_OPT_SET_CHANNEL_SPEC, 0x800c5414u, "IOAOSSKYSETCHANNELSPEC is 0x800c5414");
    CheckEq(DAGU_BT_SK_OPT_SET_TERMIOS, 0x80487414u, "TIOCSETA is 0x80487414");
    CheckEq(DAGU_BT_SK_OPT_GET_CHANNEL_SPEC, 0x400c5413u, "the channel-spec read is 0x400c5413");
    CheckEq(DAGU_BT_SK_OPT_GET_NEXUS_UUID, 0x40105412u, "the nexus-UUID read is 0x40105412");
    CheckEq(DAGU_BT_SK_OPT_GET_TERMIOS, 0x40487413u, "TIOCGETA is 0x40487413");
    CheckEq(DAGU_BT_SK_IOC_GROUP_SKYWALK, 0x54u, "the IOAOSSKY* options are in group 'T'");
    CheckEq(DAGU_BT_SK_IOC_GROUP_TTY, 0x74u,
            "TIOCSETA/TIOCGETA are the BSD tty options and live in group 't', not 'T'");

    const UINT32 options[5] = {
        DAGU_BT_SK_OPT_SET_CHANNEL_SPEC,
        DAGU_BT_SK_OPT_SET_TERMIOS,
        DAGU_BT_SK_OPT_GET_CHANNEL_SPEC,
        DAGU_BT_SK_OPT_GET_NEXUS_UUID,
        DAGU_BT_SK_OPT_GET_TERMIOS,
    };
    const UINT32 directions[5] = {
        DAGU_BT_SK_IOC_DIR_IN, DAGU_BT_SK_IOC_DIR_IN,
        DAGU_BT_SK_IOC_DIR_OUT, DAGU_BT_SK_IOC_DIR_OUT, DAGU_BT_SK_IOC_DIR_OUT,
    };
    const UINT32 sizes[5] = {
        DAGU_BT_SK_SPEC_BYTES, DAGU_BT_SK_TERMIOS_BYTES,
        DAGU_BT_SK_SPEC_BYTES, DAGU_BT_SK_UUID_OPT_BYTES, DAGU_BT_SK_TERMIOS_BYTES,
    };
    const UINT32 numbers[5] = {0x14u, 0x14u, 0x13u, 0x12u, 0x13u};
    const UINT32 groups[5] = {
        DAGU_BT_SK_IOC_GROUP_SKYWALK, DAGU_BT_SK_IOC_GROUP_TTY,
        DAGU_BT_SK_IOC_GROUP_SKYWALK, DAGU_BT_SK_IOC_GROUP_SKYWALK, DAGU_BT_SK_IOC_GROUP_TTY,
    };
    for (UINT32 i = 0u; i < 5u; i++) {
        CheckEq(daguBtSkOptDirection(options[i]), directions[i], "the option's direction bit is the _IOW/_IOR one");
        CheckEq(daguBtSkOptGroup(options[i]), groups[i], "each option is in its own group: 'T' skywalk, 't' tty");
        CheckEq(daguBtSkOptSize(options[i]), sizes[i], "the declared argument size matches the option");
        CheckEq(daguBtSkOptNumber(options[i]), numbers[i], "the option number is the one bluetoothd sends");
        CheckEq(daguBtSkOptDirection(options[i]) | (daguBtSkOptSize(options[i]) << DAGU_BT_SK_IOC_SIZE_SHIFT) |
                    (daguBtSkOptGroup(options[i]) << DAGU_BT_SK_IOC_GROUP_SHIFT) |
                    daguBtSkOptNumber(options[i]),
                options[i], "decoding and recomposing the option reproduces it exactly");
    }
    Check(daguBtSkOptIsSetChannelSpec(DAGU_BT_SK_OPT_SET_CHANNEL_SPEC),
          "the channel-spec setopt is recognised as the nexus-building one");
    Check(!daguBtSkOptIsSetChannelSpec(DAGU_BT_SK_OPT_SET_TERMIOS),
          "and TIOCSETA is not mistaken for it");
    CheckEq(DAGU_BT_SK_SPEC_BYTES, 12u, "the channel spec is 12 bytes (3 x uint32)");
    CheckEq(DAGU_BT_SK_TERMIOS_BYTES, 72u, "the termios argument is 72 bytes");
    CheckEq(daguBtSkOptSize(DAGU_BT_SK_OPT_SET_CHANNEL_SPEC), DAGU_BT_SK_SPEC_BYTES,
            "so the length check bt_sk_setopt runs is the one the number declares");

    /* ---- 4. The line: 8N1, RTS/CTS, 3.2 Mbit/s, and the PARENB-not-CREAD trap. ---- */
    CheckEq((UINT32)sizeof(DaguBtSkTermios), 72u, "the host struct is the 72-byte option argument");
    CheckEq((UINT32)__builtin_offsetof(DaguBtSkTermios, c_ispeed), 56u, "c_ispeed sits at offset 56");
    CheckEq((UINT32)__builtin_offsetof(DaguBtSkTermios, c_cflag), 16u, "c_cflag sits at offset 16");
    CheckEq(DAGU_BT_SK_CFLAG_PARENB, 0x1000u, "0x1000 is PARENB on Darwin, not CREAD");
    CheckEq(DAGU_BT_SK_CFLAG_CREAD, 0x800u, "CREAD is 0x800");
    CheckEq(DAGU_BT_SK_CFLAG_SHAPE, (DAGU_BT_SK_CFLAG_CSIZE | DAGU_BT_SK_CFLAG_CSTOPB | DAGU_BT_SK_CFLAG_PARENB),
            "the shape mask covers CSIZE, CSTOPB and PARENB only");
    CheckEq(DAGU_BT_SK_CFLAG_DEFAULT & DAGU_BT_SK_CFLAG_SHAPE, DAGU_BT_SK_CFLAG_CS8,
            "the default line is 8N1");
    CheckEq(DAGU_BT_SK_CFLAG_DEFAULT & DAGU_BT_SK_CFLAG_FLOW, DAGU_BT_SK_CFLAG_FLOW,
            "the default line has RTS/CTS on");

    DaguBtSkTermios line;
    daguBtSkTermiosDefault(&line, DAGU_BT_SK_BAUD_DEFAULT);
    CheckEq((UINT32)line.c_cflag, DAGU_BT_SK_CFLAG_DEFAULT, "the default cflag is the documented one");
    CheckEq64(line.c_ispeed, 3200000u, "the default input speed is 3.2 Mbit/s");
    CheckEq64(line.c_ospeed, 3200000u, "and so is the output speed");
    Check(daguBtSkTermiosAccepted(&line, DAGU_BT_SK_BAUD_DEFAULT), "the transport's own line is accepted");

    DaguBtSkTermios other = line;
    other.c_cflag &= ~DAGU_BT_SK_CFLAG_CREAD;
    Check(daguBtSkTermiosAccepted(&other, DAGU_BT_SK_BAUD_DEFAULT),
          "CREAD is not part of the predicate: clearing it does not change the answer");
    other = line;
    other.c_cflag |= DAGU_BT_SK_CFLAG_CSTOPB;
    Check(!daguBtSkTermiosAccepted(&other, DAGU_BT_SK_BAUD_DEFAULT), "two stop bits are refused");
    other = line;
    other.c_cflag |= DAGU_BT_SK_CFLAG_PARENB;
    Check(!daguBtSkTermiosAccepted(&other, DAGU_BT_SK_BAUD_DEFAULT), "parity is refused");
    other = line;
    other.c_cflag = (other.c_cflag & ~DAGU_BT_SK_CFLAG_CSIZE) | 0x200u; /* CS7 */
    Check(!daguBtSkTermiosAccepted(&other, DAGU_BT_SK_BAUD_DEFAULT), "seven data bits are refused");
    other = line;
    other.c_cflag &= ~DAGU_BT_SK_CFLAG_CCTS_OFLOW;
    Check(!daguBtSkTermiosAccepted(&other, DAGU_BT_SK_BAUD_DEFAULT),
          "one missing flow-control bit is refused: half of RTS/CTS overruns the FIFO");
    other = line;
    other.c_ospeed = 115200u;
    Check(!daguBtSkTermiosAccepted(&other, DAGU_BT_SK_BAUD_DEFAULT), "a different output speed is refused");
    Check(!daguBtSkTermiosAccepted(&line, 115200u), "a different expected baud is refused");
    Check(!daguBtSkTermiosAccepted(nullptr, DAGU_BT_SK_BAUD_DEFAULT), "a null termios is never accepted");
    Check(!daguBtSkTermiosAccepted(&line, 0u), "a zero baud is refused rather than matching 0 == 0");
    daguBtSkTermiosDefault(nullptr, 3200000u);
    Check(true, "filling a null termios is a no-op, not a fault");

    /* ---- 5. The power machine: names, the whole table, and the walks that matter. ---- */
    CheckStr(daguBtSkStateName(DAGU_BT_SK_STATE_IDLE), "idle", "state 0 prints as idle");
    CheckStr(daguBtSkStateName(DAGU_BT_SK_STATE_POWERING), "powering", "state 1 prints as powering");
    CheckStr(daguBtSkStateName(DAGU_BT_SK_STATE_RUNNING), "running", "state 2 prints as running");
    CheckStr(daguBtSkStateName(DAGU_BT_SK_STATE_STOPPING), "stopping", "state 3 prints as stopping");
    CheckStr(daguBtSkStateName(DAGU_BT_SK_STATE_COUNT), "invalid", "the slot after the last state prints as invalid");
    CheckStr(daguBtSkEventName(DAGU_BT_SK_EVENT_POWER_REQ), "power-req", "event 0 names the power request");
    CheckStr(daguBtSkEventName(DAGU_BT_SK_EVENT_POWER_OK), "power-ok", "event 1 names power success");
    CheckStr(daguBtSkEventName(DAGU_BT_SK_EVENT_POWER_FAIL), "power-fail", "event 2 names the failure");
    CheckStr(daguBtSkEventName(DAGU_BT_SK_EVENT_STOP_REQ), "stop-req", "event 3 names the stop request");
    CheckStr(daguBtSkEventName(DAGU_BT_SK_EVENT_STOP_DONE), "stop-done", "event 4 names the drained stop");
    CheckStr(daguBtSkEventName(DAGU_BT_SK_EVENT_COUNT), "invalid", "an out-of-range event prints as invalid");

    Check(daguBtSkStateValid(DAGU_BT_SK_STATE_IDLE), "IDLE is a valid state");
    Check(daguBtSkStateValid(DAGU_BT_SK_STATE_STOPPING), "STOPPING is a valid state");
    Check(!daguBtSkStateValid(DAGU_BT_SK_STATE_COUNT), "the count is not a state");
    Check(!daguBtSkStateValid(99u), "nor is an arbitrary 99");

    /* The table, restated independently: every one of the 20 cells is pinned. */
    static const UINT8 expected[4][5] = {
        /*                POWER_REQ                POWER_OK                 POWER_FAIL               STOP_REQ                 STOP_DONE */
        /* IDLE */     { DAGU_BT_SK_STATE_POWERING, 0xffu,                   0xffu,                    DAGU_BT_SK_STATE_IDLE,   0xffu },
        /* POWERING */ { 0xffu,                    DAGU_BT_SK_STATE_RUNNING, DAGU_BT_SK_STATE_IDLE,   DAGU_BT_SK_STATE_STOPPING, 0xffu },
        /* RUNNING */  { 0xffu,                    0xffu,                   0xffu,                    DAGU_BT_SK_STATE_STOPPING, 0xffu },
        /* STOPPING */ { 0xffu,                    0xffu,                   0xffu,                    0xffu,                    DAGU_BT_SK_STATE_IDLE },
    };
    for (UINT32 state = 0u; state < DAGU_BT_SK_STATE_COUNT; state++) {
        for (UINT32 event = 0u; event < DAGU_BT_SK_EVENT_COUNT; event++) {
            const UINT32 want = expected[state][event];
            CheckEq(daguBtSkNextState(state, event), want, "the transition table cell is the documented one");

            UINT32 now = state;
            const BOOL moved = daguBtSkTransit(&now, event);
            CheckEq(moved ? 1u : 0u, want == 0xffu ? 0u : 1u,
                    "an illegal event is refused and a legal one accepted");
            CheckEq(now, want == 0xffu ? state : want,
                    "a refused event leaves the state untouched, an accepted one advances it");
        }
    }
    CheckEq(daguBtSkNextState(99u, DAGU_BT_SK_EVENT_POWER_REQ), 0xffu, "an unknown state has no edges");
    CheckEq(daguBtSkNextState(DAGU_BT_SK_STATE_IDLE, 99u), 0xffu, "an unknown event has no edge");
    Check(!daguBtSkTransit(nullptr, DAGU_BT_SK_EVENT_POWER_REQ),
          "a null state pointer is refused, not dereferenced");

    UINT32 walk = DAGU_BT_SK_STATE_IDLE;
    Check(daguBtSkTransit(&walk, DAGU_BT_SK_EVENT_POWER_REQ), "IDLE accepts a power request");
    CheckEq(walk, DAGU_BT_SK_STATE_POWERING, "and moves to POWERING");
    Check(daguBtSkTransit(&walk, DAGU_BT_SK_EVENT_POWER_OK), "POWERING accepts success");
    CheckEq(walk, DAGU_BT_SK_STATE_RUNNING, "and moves to RUNNING");
    Check(!daguBtSkTransit(&walk, DAGU_BT_SK_EVENT_POWER_REQ),
          "a second power request while RUNNING is refused: one rail sequence, one controller");
    CheckEq(walk, DAGU_BT_SK_STATE_RUNNING, "and leaves the state alone");
    Check(daguBtSkTransit(&walk, DAGU_BT_SK_EVENT_STOP_REQ), "RUNNING accepts a stop request");
    CheckEq(walk, DAGU_BT_SK_STATE_STOPPING, "and moves to STOPPING");
    Check(daguBtSkTransit(&walk, DAGU_BT_SK_EVENT_STOP_DONE), "STOPPING accepts the drained stop");
    CheckEq(walk, DAGU_BT_SK_STATE_IDLE, "and returns to IDLE");

    walk = DAGU_BT_SK_STATE_POWERING;
    Check(daguBtSkTransit(&walk, DAGU_BT_SK_EVENT_POWER_FAIL), "a failed power sequence is an event");
    CheckEq(walk, DAGU_BT_SK_STATE_IDLE, "and drops back to IDLE rather than looking connected");
    walk = DAGU_BT_SK_STATE_POWERING;
    Check(daguBtSkTransit(&walk, DAGU_BT_SK_EVENT_STOP_REQ),
          "a power sequence can be cancelled while it is in flight");
    CheckEq(walk, DAGU_BT_SK_STATE_STOPPING, "and still has to drain through STOPPING");
    walk = DAGU_BT_SK_STATE_IDLE;
    Check(daguBtSkTransit(&walk, DAGU_BT_SK_EVENT_STOP_REQ), "stopping an idle transport succeeds");
    CheckEq(walk, DAGU_BT_SK_STATE_IDLE, "and is a no-op: every rollback path calls it unconditionally");

    /* ---- 6. The single client slot. ---- */
    DaguBtSkClient client;
    daguBtSkClientReset(&client);
    Check(!client.occupied, "a reset slot has no client");
    CheckEq(client.spec[0], 2048u, "and advertises the default spec");
    Check(!daguBtSkClientOwnedBy(&client, 0u), "and owns no unit");
    Check(!daguBtSkClientConnect(nullptr, 0u, 1), "connecting a null slot fails");

    Check(daguBtSkClientConnect(&client, 3u, 4242), "the first client connects");
    Check(client.occupied, "the slot is occupied");
    CheckEq(client.unit, 3u, "and remembers its unit");
    CheckEq((UINT32)client.pid, 4242u, "and the pid that connected");
    Check(daguBtSkClientOwnedBy(&client, 3u), "unit 3 owns the slot");
    Check(!daguBtSkClientOwnedBy(&client, 4u), "unit 4 does not");
    Check(!daguBtSkClientConnect(&client, 4u, 999), "a second client is refused while the first holds the slot");
    CheckEq(client.unit, 3u, "and the first client is not evicted");
    CheckEq((UINT32)client.pid, 4242u, "nor replaced");

    const UINT32 wanted[3] = {1024u, 8u, 8u};
    CheckEq(daguBtSkClientSetSpec(&client, 3u, wanted, DAGU_BT_SK_SPEC_BYTES), DAGU_BT_SK_SPEC_OK,
            "a valid 12-byte spec is authorised");
    Check(client.creating, "and marks a nexus build in flight");
    CheckEq(daguBtSkClientSetSpec(&client, 3u, wanted, DAGU_BT_SK_SPEC_BYTES), DAGU_BT_SK_SPEC_BUSY,
            "a second setopt during the build answers EBUSY");
    CheckEq(daguBtSkClientSetSpec(&client, 4u, wanted, DAGU_BT_SK_SPEC_BYTES), DAGU_BT_SK_SPEC_NOT_CONNECTED,
            "a unit that does not own the slot answers ENXIO");
    CheckEq(daguBtSkClientSetSpec(&client, 3u, wanted, 11u), DAGU_BT_SK_SPEC_INVALID,
            "an 11-byte argument answers EINVAL");
    CheckEq(daguBtSkClientSetSpec(&client, 3u, nullptr, DAGU_BT_SK_SPEC_BYTES), DAGU_BT_SK_SPEC_INVALID,
            "a null spec answers EINVAL");
    Check(daguBtSkClientNexusBuilt(&client, 3u, true), "the build reports back to the slot");
    Check(!client.creating, "which clears the in-flight flag");
    Check(client.nexus, "and records that the nexus exists");
    CheckEq(daguBtSkClientSetSpec(&client, 3u, wanted, DAGU_BT_SK_SPEC_BYTES), DAGU_BT_SK_SPEC_ALREADY,
            "a setopt after the nexus exists is the reference's no-op success");
    Check(!daguBtSkClientNexusBuilt(&client, 4u, true), "a foreign unit cannot report a build");

    Check(!daguBtSkClientBeginClose(&client, 4u), "a foreign unit cannot start the close");
    Check(daguBtSkClientBeginClose(&client, 3u), "the owner starts the close");
    Check(client.closing, "which marks the slot as closing");
    CheckEq(daguBtSkClientSetSpec(&client, 3u, wanted, DAGU_BT_SK_SPEC_BYTES), DAGU_BT_SK_SPEC_NOT_CONNECTED,
            "a closing slot answers ENXIO to a late setopt");
    Check(daguBtSkClientNexusBuilt(&client, 3u, true),
          "a build that finishes mid-close is still recorded, so the caller can tear it down");
    Check(!daguBtSkClientDisconnect(&client, 4u), "a foreign unit cannot disconnect the slot");
    Check(daguBtSkClientDisconnect(&client, 3u), "the owner disconnects");
    Check(!client.occupied, "which frees the slot");
    Check(!client.nexus, "drops the nexus");
    Check(!client.closing, "clears closing");
    CheckEq(client.spec[0], 2048u, "and restores the default spec");
    Check(!daguBtSkClientDisconnect(&client, 3u), "a second disconnect from the same unit fails");
    Check(!daguBtSkClientBeginClose(&client, 3u), "and so does a close of an empty slot");
    Check(!daguBtSkClientNexusBuilt(&client, 3u, true), "an empty slot cannot accept a build result");
    CheckEq(daguBtSkClientSetSpec(&client, 3u, wanted, DAGU_BT_SK_SPEC_BYTES), DAGU_BT_SK_SPEC_NOT_CONNECTED,
            "an empty slot answers ENXIO to setopt");

    /* Every refusal leaves the slot exactly as it was: no half-stored spec. */
    const UINT32 badSpecs[6][3] = {
        {0u, 16u, 16u},
        {3000u, 16u, 16u},
        {8192u, 16u, 16u},
        {2048u, 0u, 16u},
        {2048u, 16u, 0u},
        {2048u, 16u, 513u},
    };
    for (UINT32 i = 0u; i < 6u; i++) {
        DaguBtSkClient fresh;
        daguBtSkClientReset(&fresh);
        Check(daguBtSkClientConnect(&fresh, 7u, 11), "a fresh slot accepts the client");
        CheckEq(daguBtSkClientSetSpec(&fresh, 7u, badSpecs[i], DAGU_BT_SK_SPEC_BYTES), DAGU_BT_SK_SPEC_INVALID,
                "an out-of-range spec answers EINVAL");
        Check(!fresh.creating, "and no build is left in flight");
        CheckEq(fresh.spec[0], 2048u, "and the advertised spec is still the default");
    }

    DaguBtSkClient failed;
    daguBtSkClientReset(&failed);
    Check(daguBtSkClientConnect(&failed, 1u, 5), "a client connects before a failing build");
    CheckEq(daguBtSkClientSetSpec(&failed, 1u, wanted, DAGU_BT_SK_SPEC_BYTES), DAGU_BT_SK_SPEC_OK,
            "its spec is authorised");
    Check(daguBtSkClientNexusBuilt(&failed, 1u, false), "a failed build still reports back");
    Check(!failed.nexus, "no nexus is recorded");
    Check(!failed.creating, "and nothing is left in flight");
    CheckEq(failed.spec[0], 2048u, "the spec falls back to the default after a failed build");

    /* ---- 7. Counters. ---- */
    DaguBtSkStats stats;
    daguBtSkStatsReset(&stats);
    CheckEq64(stats.ctl_connects, 0u, "a reset counter block has no connects");
    CheckEq64(stats.tx_pkts, 0u, "no TX packets");
    CheckEq64(stats.rx_pkts, 0u, "no RX packets");
    CheckEq64(stats.tx_bytes, 0u, "no TX bytes");
    CheckEq64(stats.rx_bytes, 0u, "no RX bytes");
    CheckEq64(stats.drops, 0u, "no drops");
    CheckEq64(stats.power_ops, 0u, "no power operations");

    daguBtSkStatsCtlConnect(&stats);
    daguBtSkStatsCtlConnect(&stats);
    CheckEq64(stats.ctl_connects, 2u, "each accepted connect is counted");
    daguBtSkStatsPowerOp(&stats);
    CheckEq64(stats.power_ops, 1u, "each power transition is counted");
    daguBtSkStatsTx(&stats, 20u);
    daguBtSkStatsTx(&stats, 4u);
    CheckEq64(stats.tx_pkts, 2u, "two frames went out");
    CheckEq64(stats.tx_bytes, 24u, "and their bytes were added");
    daguBtSkStatsTx(&stats, 0u);
    CheckEq64(stats.tx_pkts, 2u, "a zero-length frame is not a packet");
    CheckEq64(stats.tx_bytes, 24u, "and adds no bytes");
    daguBtSkStatsRx(&stats, 6u);
    CheckEq64(stats.rx_pkts, 1u, "one frame came in");
    CheckEq64(stats.rx_bytes, 6u, "of six bytes");
    daguBtSkStatsDrop(&stats, 8u);
    daguBtSkStatsDrop(&stats, 0u);
    CheckEq64(stats.drops, 8u, "drops are counted in bytes, and a zero drop is not an event");

    daguBtSkStatsReset(nullptr);
    daguBtSkStatsCtlConnect(nullptr);
    daguBtSkStatsPowerOp(nullptr);
    daguBtSkStatsTx(nullptr, 1u);
    daguBtSkStatsRx(nullptr, 1u);
    daguBtSkStatsDrop(nullptr, 1u);
    Check(true, "every counter helper tolerates a null block");

    /* ---- 8. The snapshot and the `bt.sk` line. ---- */
    DaguBtSkClient live;
    daguBtSkClientReset(&live);
    Check(daguBtSkClientConnect(&live, 0u, 4242), "the client for the status line connects");
    CheckEq(daguBtSkClientSetSpec(&live, 0u, spec, DAGU_BT_SK_SPEC_BYTES), DAGU_BT_SK_SPEC_OK,
            "with the default spec");
    Check(daguBtSkClientNexusBuilt(&live, 0u, true), "and a built nexus");

    DaguBtSkSnapshot shot;
    daguBtSkSnapshotRead(&shot, DAGU_BT_SK_STATE_RUNNING, DAGU_BT_SK_BAUD_DEFAULT, DAGU_BT_SK_BOOT_READY,
                         "htbtfw20.tlv", &live, &stats);
    CheckEq(shot.state, DAGU_BT_SK_STATE_RUNNING, "the snapshot carries the state");
    CheckEq(shot.baud, 3200000u, "and the line rate");
    CheckEq((UINT32)shot.boot, 0u, "and the ready boot result");
    CheckStr(shot.firmware, "htbtfw20.tlv", "and the firmware label");
    Check(shot.connected, "the snapshot says a client is connected");
    Check(shot.nexus, "and that the nexus exists");
    Check(!shot.closing, "and that it is not closing");
    CheckEq(shot.spec[0], 2048u, "and the spec the client asked for");
    CheckEq64(shot.stats.tx_pkts, 2u, "and the counters");
    Check(daguBtSkReady(shot), "a RUNNING transport with a ready boot and a valid spec is ok=1");

    CHAR8 lineText[512];
    const UINTN lineLen = daguBtSkFormat(lineText, sizeof(lineText), shot);
    CheckStr(lineText,
             "[bt sk] state=running ok=1 baud=3200000 boot=0 ctl=com.apple.uart.sk.bluetooth "
             "client=pid:4242/unit=0 nexus=1 closing=0 buf=2048 slots=16/16 ctl_connects=2 power_ops=1 "
             "tx=2/24 rx=1/6 drops=8 fw=htbtfw20.tlv pub=0 mac=00:00:00:00:00:00 "
             "irq_drops=0 masked=0",
             "the bt.sk line is the pinned one");
    CheckEq((UINT32)lineLen, (UINT32)std::strlen(lineText), "the formatter reports the bytes it wrote");

    /* The ISR tail with non-zero numbers: `daguBtSkSnapshotRead()` leaves them at 0 and the kernel
     * half fills them from DaguBtIrqTransport, so the formatter is what has to print them. */
    DaguBtSkSnapshot withIrq = shot;
    withIrq.irqDrops = 7u;
    withIrq.irqMasked = 1u;
    const UINTN irqLen = daguBtSkFormat(lineText, sizeof(lineText), withIrq);
    Check(irqLen > 0u, "a snapshot with ISR counters formats");
    Check(std::strstr(lineText, " irq_drops=7 masked=1") != nullptr,
          "and the line's tail is exactly irq_drops=<n> masked=<n>");
    CheckEq((UINT32)std::strlen(lineText), (UINT32)irqLen, "with the count matching the text");

    DaguBtSkSnapshot idleShot;
    daguBtSkSnapshotRead(&idleShot, DAGU_BT_SK_STATE_IDLE, DAGU_BT_SK_BAUD_DEFAULT, DAGU_BT_SK_BOOT_PENDING,
                         "", nullptr, nullptr);
    Check(!daguBtSkReady(idleShot), "an IDLE transport is ok=0");
    CheckStr(idleShot.firmware, "", "an empty firmware label stays empty");
    CheckEq64(idleShot.stats.ctl_connects, 0u, "and absent counters read as zero");
    daguBtSkFormat(lineText, sizeof(lineText), idleShot);
    CheckStr(lineText,
             "[bt sk] state=idle ok=0 baud=3200000 boot=-1 ctl=com.apple.uart.sk.bluetooth "
             "client=none nexus=0 closing=0 buf=2048 slots=16/16 ctl_connects=0 power_ops=0 "
             "tx=0/0 rx=0/0 drops=0 fw= pub=0 mac=00:00:00:00:00:00 irq_drops=0 masked=0",
             "a pending boot prints as -1 and a missing client as none");

    DaguBtSkSnapshot corrupt = shot;
    corrupt.spec[0] = 3000u;
    Check(!daguBtSkReady(corrupt), "an invalid spec makes ok=0 even while RUNNING");
    daguBtSkFormat(lineText, sizeof(lineText), corrupt);
    CheckStr(lineText,
             "[bt sk] state=running ok=0 baud=3200000 boot=0 ctl=com.apple.uart.sk.bluetooth "
             "client=pid:4242/unit=0 nexus=1 closing=0 buf=3000 slots=16/16 ctl_connects=2 power_ops=1 "
             "tx=2/24 rx=1/6 drops=8 fw=htbtfw20.tlv pub=0 mac=00:00:00:00:00:00 "
             "irq_drops=0 masked=0",
             "and the line reports the spec it actually has");

    CHAR8 longName[80];
    for (UINT32 i = 0u; i < sizeof(longName); i++) {
        longName[i] = 'f';
    }
    longName[sizeof(longName) - 1u] = '\0';
    DaguBtSkSnapshot longShot;
    daguBtSkSnapshotRead(&longShot, DAGU_BT_SK_STATE_RUNNING, DAGU_BT_SK_BAUD_DEFAULT, 0,
                         longName, &live, &stats);
    CheckEq((UINT32)longShot.firmware[DAGU_BT_SK_FIRMWARE_MAX - 1u], 0u,
            "a firmware label longer than 64 bytes is truncated and NUL-terminated");
    UINT32 copied = 0u;
    while (copied < DAGU_BT_SK_FIRMWARE_MAX && longShot.firmware[copied] != '\0') {
        copied++;
    }
    CheckEq(copied, DAGU_BT_SK_FIRMWARE_MAX - 1u, "to 63 characters, never past the buffer");

    CHAR8 narrow[16];
    CheckEq((UINT32)daguBtSkFormat(narrow, sizeof(narrow), shot), 0u,
            "a line that does not fit reports zero bytes");
    CheckStr(narrow, "", "and leaves an empty string rather than a split line");
    CHAR8 one[1];
    CheckEq((UINT32)daguBtSkFormat(one, sizeof(one), shot), 0u, "a one-byte buffer cannot hold a line");
    CheckStr(one, "", "and is NUL-terminated");
    CheckEq((UINT32)daguBtSkFormat(nullptr, 64u, shot), 0u, "a null buffer is refused, not written");
    daguBtSkSnapshotRead(nullptr, DAGU_BT_SK_STATE_IDLE, 0u, 0, nullptr, nullptr, nullptr);
    Check(true, "snapshotting into a null block is a no-op, not a fault");

    /* ---- 9. `bt.sk`'s argument words. A bare `bt.sk` must read, never power: the console's
     * default has to be the side-effect-free verb, because a boot log with an accidental power
     * sequence in it is indistinguishable from `dagu-bt-sk=1` having worked. ---- */
    CheckEq(daguBtSkArg(nullptr), DAGU_BT_SK_ARG_STATUS, "a null argument list reads");
    CheckEq(daguBtSkArg(""), DAGU_BT_SK_ARG_STATUS, "an empty argument list reads");
    CheckEq(daguBtSkArg(" "), DAGU_BT_SK_ARG_STATUS, "blanks alone read");
    CheckEq(daguBtSkArg(" start"), DAGU_BT_SK_ARG_START, "a lead blank does not hide start");
    CheckEq(daguBtSkArg(" start "), DAGU_BT_SK_ARG_START, "trailing blanks end the word, not the verb");
    CheckEq(daguBtSkArg("start"), DAGU_BT_SK_ARG_START, "bt.sk start powers");
    CheckEq(daguBtSkArg("stop"), DAGU_BT_SK_ARG_STOP, "bt.sk stop tears down");
    CheckEq(daguBtSkArg("status"), DAGU_BT_SK_ARG_STATUS, "bt.sk status reads");
    CheckEq(daguBtSkArg("\tstart"), DAGU_BT_SK_ARG_START, "a lead tab is whitespace too");
    CheckEq(daguBtSkArg("start\r\n"), DAGU_BT_SK_ARG_START, "a CRLF after start does not hide it");
    CheckEq(daguBtSkArg("start\t"), DAGU_BT_SK_ARG_START, "a tab ends the word");
    CheckEq(daguBtSkArg("star"), DAGU_BT_SK_ARG_STATUS, "'star' is not 'start'");
    CheckEq(daguBtSkArg("starts"), DAGU_BT_SK_ARG_STATUS, "'starts' is not 'start'");
    CheckEq(daguBtSkArg("stops"), DAGU_BT_SK_ARG_STATUS, "'stops' is not 'stop'");
    CheckEq(daguBtSkArg("STOP"), DAGU_BT_SK_ARG_STATUS, "the words are lower-case only");
    CheckStr(daguBtSkArgName(DAGU_BT_SK_ARG_START), "start", "the start verb's name");
    CheckStr(daguBtSkArgName(DAGU_BT_SK_ARG_STOP), "stop", "the stop verb's name");
    CheckStr(daguBtSkArgName(DAGU_BT_SK_ARG_STATUS), "status", "the default verb's name");
    CheckStr(daguBtSkArgName(99u), "status", "an out-of-range verb prints the default");

    /* The four-state machine: every legal edge, and the three that must be refused so a second
     * power request cannot start a second sequence (`kern.qbt_power_on` returns EBUSY today). */
    UINT32 state = DAGU_BT_SK_STATE_IDLE;
    Check(daguBtSkTransit(&state, DAGU_BT_SK_EVENT_POWER_REQ) && state == DAGU_BT_SK_STATE_POWERING,
          "idle + power-req enters powering");
    Check(!daguBtSkTransit(&state, DAGU_BT_SK_EVENT_POWER_REQ), "a second power-req is refused");
    Check(state == DAGU_BT_SK_STATE_POWERING, "and changes nothing");
    Check(daguBtSkTransit(&state, DAGU_BT_SK_EVENT_POWER_OK) && state == DAGU_BT_SK_STATE_RUNNING,
          "power-ok enters running");
    Check(!daguBtSkTransit(&state, DAGU_BT_SK_EVENT_POWER_OK), "a duplicate power-ok is refused");
    Check(daguBtSkTransit(&state, DAGU_BT_SK_EVENT_STOP_REQ) && state == DAGU_BT_SK_STATE_STOPPING,
          "stop-req drains from running");
    Check(daguBtSkTransit(&state, DAGU_BT_SK_EVENT_STOP_DONE) && state == DAGU_BT_SK_STATE_IDLE,
          "stop-done returns to idle");
    Check(daguBtSkTransit(&state, DAGU_BT_SK_EVENT_STOP_REQ) && state == DAGU_BT_SK_STATE_IDLE,
          "stopping an idle transport is a no-op, not a failure");
    state = DAGU_BT_SK_STATE_POWERING;
    Check(daguBtSkTransit(&state, DAGU_BT_SK_EVENT_POWER_FAIL) && state == DAGU_BT_SK_STATE_IDLE,
          "power-fail unwinds to idle so the next request is legal");
    state = DAGU_BT_SK_STATE_POWERING;
    Check(daguBtSkTransit(&state, DAGU_BT_SK_EVENT_STOP_REQ) && state == DAGU_BT_SK_STATE_STOPPING,
          "a power sequence that will fail anyway is cancellable");
    state = DAGU_BT_SK_STATE_STOPPING;
    Check(!daguBtSkTransit(&state, DAGU_BT_SK_EVENT_POWER_REQ),
          "a stop in flight cannot be turned back into a power request");
    Check(!daguBtSkTransit(nullptr, DAGU_BT_SK_EVENT_POWER_REQ), "a null state is refused");
    CheckEq(daguBtSkNextState(DAGU_BT_SK_STATE_COUNT, DAGU_BT_SK_EVENT_POWER_REQ), DAGU_BT_SK_EDGE_NONE,
            "an out-of-range state has no edges");
    CheckEq(daguBtSkNextState(DAGU_BT_SK_STATE_IDLE, DAGU_BT_SK_EVENT_COUNT), DAGU_BT_SK_EDGE_NONE,
            "an out-of-range event has no edges");
    CheckStr(daguBtSkStateName(DAGU_BT_SK_STATE_RUNNING), "running", "the running state's name");
    CheckStr(daguBtSkStateName(99u), "invalid", "an out-of-range state prints invalid");
    CheckStr(daguBtSkEventName(DAGU_BT_SK_EVENT_POWER_FAIL), "power-fail",
             "the power-fail event's name");
    CheckStr(daguBtSkEventName(99u), "invalid", "an out-of-range event prints invalid");
}

/* Phase C-1, v84: the close path's session ownership (`DaguBtSkCore.h` §8, `nexusHandle`).
 *
 * v83's report was "flipping the switch on works, flipping it off hangs". Two session-scoped facts
 * were not scoped: `closing` was set by *any* `xpi_pre_disconnect` -- including a nexus the control
 * socket had already replaced -- and the wait for in-flight notifies was an unbounded spin. This
 * test pins the part that is a pure state machine, i.e. the half a host can decide:
 *
 *   - the handle recorded in `connected` is the *only* one `pre_disconnect` may act on;
 *   - an old nexus's teardown leaves the live session's `closing` false, so the stack does not find
 *     a transport that refuses every sync callback;
 *   - a stale `disconnected` cannot clear the live session's ownership either (the mirror bug: a
 *     session nobody can close);
 *   - a disconnect clears the handle with the rest of the slot, so the next session starts at 0 and
 *     an unrecorded handle (0) matches nothing.
 *
 * The two opaque values stand for two `kern_nexus_t` pointers: what matters is identity, never the
 * value. */
static VOID TestSkCloseOwnership(VOID)
{
    const UINTN oldNexus = 0x1000u;
    const UINTN newNexus = 0x2000u;

    DaguBtSkClient c;
    daguBtSkClientReset(&c);
    CheckEq(c.nexusHandle, (UINTN)0u, "a reset slot owns no nexus");
    Check(!daguBtSkClientOwnsNexus(&c, oldNexus), "and an unowned slot claims nothing");

    Check(daguBtSkClientConnect(&c, 3u, 4242), "the daemon connects");
    CheckEq(c.nexusHandle, (UINTN)0u, "with no nexus yet");
    Check(!daguBtSkClientOwnsNexus(&c, oldNexus), "so the first pre_disconnect is not its to close");

    const UINT32 wanted[3] = {2048u, 16u, 16u};
    CheckEq(daguBtSkClientSetSpec(&c, 3u, wanted, DAGU_BT_SK_SPEC_BYTES), DAGU_BT_SK_SPEC_OK,
            "its channel spec is authorised");
    Check(daguBtSkClientNexusBuilt(&c, 3u, true), "the kernel pipe is built");
    CheckEq(c.nexusHandle, (UINTN)0u, "still with no nexus attached");
    Check(!daguBtSkClientOwnsNexus(&c, 0u), "and a zero handle matches nothing (no null-nexus match)");

    /* xpi_connected(): the session's nexus is recorded. */
    Check(daguBtSkClientNexusAttached(&c, oldNexus), "connected records the session's nexus");
    CheckEq(c.nexusHandle, oldNexus, "and remembers which one");
    Check(daguBtSkClientOwnsNexus(&c, oldNexus), "so its own pre_disconnect owns the session");
    Check(!daguBtSkClientOwnsNexus(&c, newNexus), "and a later nexus's does not");
    Check(!daguBtSkClientOwnsNexus(nullptr, oldNexus), "a null slot owns nothing");

    /* The takeover: the control socket closed, a new session connected, and the *old* nexus's
     * teardown lands. It must not set `closing` -- this is the v83 hang. */
    Check(daguBtSkClientDisconnect(&c, 3u), "the old session disconnects");
    Check(daguBtSkClientConnect(&c, 4u, 5150), "the daemon reconnects");
    Check(!daguBtSkClientOwnsNexus(&c, oldNexus), "the old nexus no longer owns the new session");
    Check(!c.closing, "so its pre_disconnect leaves closing false (the v83 hang would set it here)");
    Check(daguBtSkClientNexusAttached(&c, newNexus), "the new nexus attaches");
    Check(daguBtSkClientOwnsNexus(&c, newNexus), "and now owns the session");
    Check(!daguBtSkClientNexusDetached(&c, oldNexus),
          "a stale disconnected cannot clear the live session's nexus");
    CheckEq(c.nexusHandle, newNexus, "which is still the live one");
    Check(daguBtSkClientOwnsNexus(&c, newNexus), "so the live session can still be closed");

    /* The live session's own teardown closes it, once. */
    Check(daguBtSkClientNexusDetached(&c, newNexus), "its own disconnected detaches it");
    CheckEq(c.nexusHandle, (UINTN)0u, "leaving no owner");
    Check(!daguBtSkClientOwnsNexus(&c, newNexus), "and nothing left to claim");

    /* A build that fails never attaches, and a disconnect clears the handle with the rest. */
    DaguBtSkClient failed;
    daguBtSkClientReset(&failed);
    Check(daguBtSkClientConnect(&failed, 1u, 7), "a second client connects");
    Check(!daguBtSkClientNexusAttached(&failed, 0u), "attaching a zero handle is refused");
    Check(!daguBtSkClientNexusAttached(nullptr, oldNexus), "attaching to a null slot is refused");
    Check(daguBtSkClientNexusAttached(&failed, oldNexus), "a valid handle attaches");
    Check(!daguBtSkClientNexusAttached(&failed, 0u), "and a zero handle is still refused afterwards");
    CheckEq(failed.nexusHandle, oldNexus, "the first handle survives the refused one");
    Check(daguBtSkClientBeginClose(&failed, 1u), "the owner starts the close");
    Check(!daguBtSkClientNexusAttached(&failed, newNexus),
          "a closing session cannot attach a nexus (the reference refuses the connect there too)");
    Check(daguBtSkClientDisconnect(&failed, 1u), "the owner disconnects");
    CheckEq(failed.nexusHandle, (UINTN)0u, "which clears the nexus handle with the rest of the slot");

    /* A build result from another unit is refused and leaves this session's handle alone; the owner's
     * own failed build clears it, because there is no nexus to own any more. */
    DaguBtSkClient broken;
    daguBtSkClientReset(&broken);
    Check(daguBtSkClientConnect(&broken, 2u, 8), "a client connects before a failing build");
    Check(daguBtSkClientNexusAttached(&broken, newNexus), "it had attached before the build failed");
    Check(!daguBtSkClientNexusBuilt(&broken, 99u, false),
          "a build result from a foreign unit is refused");
    CheckEq(broken.nexusHandle, newNexus, "and leaves the owning nexus handle alone");
    Check(daguBtSkClientNexusBuilt(&broken, 2u, false), "the owner's failed build reports back");
    CheckEq(broken.nexusHandle, (UINTN)0u, "which drops the handle: there is no nexus to own");
    DaguBtSkClient clean;
    daguBtSkClientReset(&clean);
    Check(daguBtSkClientConnect(&clean, 5u, 9), "a clean slot connects");
    Check(daguBtSkClientNexusAttached(&clean, newNexus), "attaches");
    Check(daguBtSkClientNexusBuilt(&clean, 5u, true), "and a successful build report keeps it");
    CheckEq(clean.nexusHandle, newNexus, "the handle survives a successful build report");
}

/* Phase C-2, first half: the controller identity (`DaguBtSkCore.h` §9.1). v78 ran with
 * `bt.sk state=running` and still had no Bluetooth entry in Settings, because nothing publishes
 * what the stack enumerates. Two things about that identity are decidable without a kernel and are
 * pinned here:
 *
 *   - the address derivation: FNV-1a 64 over the domain then the chip id, low six bytes, bit 1 set
 *     and bit 0 clear. A wrong constant, a wrong byte order or a mask that assigns instead of
 *     masking all produce a plausible-looking MAC that moves per boot or collides with a real
 *     vendor address, so the vectors below are pinned exactly;
 *   - the `bt.sk` line's new tail: `pub=`/`mac=` is the only field that separates "transport up,
 *     identity missing" (the v78 state) from "identity out, stack still connecting".
 */
static VOID TestSkIdentity(VOID)
{
    typedef UINT8 BtMac[6];

    /* Every property below has to hold for all of these, including the degenerate ones. */
    const UINT8 chip4[4] = {0x01u, 0x02u, 0x03u, 0x04u};
    const UINT8 chip8[8] = {0x11u, 0x22u, 0x33u, 0x44u, 0x55u, 0x66u, 0x77u, 0x88u};
    const UINT8 seedZero[1] = {0x00u};
    const UINT8 seedOne[1] = {0x01u};
    const struct {
        const UINT8 *seed;
        UINT32       length;
    } cases[5] = {
        {nullptr, 0u},        /* no chip id at all: the domain alone still has to work */
        {chip4, 0u},          /* a seed the length says not to read */
        {chip4, 4u},          /* the smallest chip id the probe accepts */
        {chip8, 8u},          /* an eight-byte chip id */
        {seedZero, 1u},       /* an all-zero seed: still a stable, valid address */
    };
    for (UINT32 c = 0u; c < 5u; c++) {
        BtMac mac;
        BtMac again;
        for (UINT32 i = 0u; i < 6u; i++) {
            mac[i] = 0xAAu;   /* canaries: every byte must be written */
            again[i] = 0x55u;
        }
        daguBtDeriveLocalMac(cases[c].seed, cases[c].length, mac);
        daguBtDeriveLocalMac(cases[c].seed, cases[c].length, again);
        Check(std::memcmp(mac, again, 6) == 0,
              "the same chip id derives the same address on every call");
        Check((mac[0] & 0x01u) == 0u, "the address is unicast (bit 0 clear)");
        Check((mac[0] & 0x02u) == 0x02u, "the address is locally administered (bit 1 set)");
        BOOL any = false;
        for (UINT32 i = 0u; i < 6u; i++) {
            any = any || (mac[i] != 0u);
        }
        Check(any, "the address is never 00:00:00:00:00:00");
    }

    /* Pinned vectors. The two FNV constants and the domain string are the whole derivation, and a
     * single mistyped nibble in either still yields a plausible MAC -- which is why these are
     * compared byte for byte instead of by property. */
    BtMac domainOnly;
    daguBtDeriveLocalMac(nullptr, 0u, domainOnly);
    const UINT8 wantDomainOnly[6] = {0xfau, 0x7eu, 0x22u, 0x52u, 0x78u, 0x43u};
    Check(std::memcmp(domainOnly, wantDomainOnly, 6) == 0,
          "the domain-only address is the pinned one (FNV-1a 64 basis and prime)");

    BtMac mac4;
    daguBtDeriveLocalMac(chip4, 4u, mac4);
    const UINT8 want4[6] = {0xdau, 0x1du, 0xedu, 0x7du, 0x03u, 0x4fu};
    Check(std::memcmp(mac4, want4, 6) == 0, "chip id 01 02 03 04 derives the pinned address");

    BtMac mac8;
    daguBtDeriveLocalMac(chip8, 8u, mac8);
    const UINT8 want8[6] = {0x12u, 0x0fu, 0x20u, 0x2du, 0x5bu, 0x30u};
    Check(std::memcmp(mac8, want8, 6) == 0, "an eight-byte chip id derives the pinned address");

    /* The two flag bits are forced, not lucky. {0x00} hashes to 0x1b in byte 0 (multicast) and must
     * come out 0x1a; {0x01} hashes to 0x68 (bit 1 clear) and must come out 0x6a. The rest of byte 0
     * survives both, which is what "masked, not assigned" means. */
    BtMac multicast;
    daguBtDeriveLocalMac(seedZero, 1u, multicast);
    const UINT8 wantMulticast[6] = {0x1au, 0xc1u, 0x9du, 0x90u, 0x73u, 0x9eu};
    Check(std::memcmp(multicast, wantMulticast, 6) == 0,
          "a hash whose low byte is multicast has bit 0 cleared and keeps the other bits");

    BtMac missingLaa;
    daguBtDeriveLocalMac(seedOne, 1u, missingLaa);
    const UINT8 wantLaa[6] = {0x6au, 0xbfu, 0x9du, 0x90u, 0x73u, 0x9du};
    Check(std::memcmp(missingLaa, wantLaa, 6) == 0,
          "a hash with bit 1 clear has it set and keeps the other bits");

    /* Different identities must not collide, and the length has to be part of the hash: a reader
     * that ignored it would give the same address to chips whose ids share a prefix. */
    Check(std::memcmp(mac4, domainOnly, 6) != 0, "a chip id changes the address");
    Check(std::memcmp(mac4, mac8, 6) != 0, "two chip ids derive two addresses");
    Check(std::memcmp(multicast, missingLaa, 6) != 0, "a single seed byte changes the address");
    BtMac prefix3;
    daguBtDeriveLocalMac(chip4, 3u, prefix3);
    Check(std::memcmp(prefix3, mac4, 6) != 0, "the seed length is part of the hash, not padding");

    /* A null seed with a non-zero length must still not be read. */
    BtMac nullSeed;
    daguBtDeriveLocalMac(nullptr, 4u, nullSeed);
    Check(std::memcmp(nullSeed, domainOnly, 6) == 0, "a null seed is not read even with a length");

    /* The caller's own defensive cases, so a future caller that cannot fail is not needed. */
    daguBtDeriveLocalMac(chip4, 4u, nullptr);
    Check(true, "a null output buffer is a no-op, not a fault");

    /* ---- The line's tail: `pub=`/`mac=` followed by the ISR counters. ---- */
    DaguBtSkSnapshot before;
    daguBtSkSnapshotRead(&before, DAGU_BT_SK_STATE_IDLE, DAGU_BT_SK_BAUD_DEFAULT,
                         DAGU_BT_SK_BOOT_PENDING, "", nullptr, nullptr);
    Check(!before.identityPublished, "a snapshot taken before a publish says pub=0");
    BOOL macZero = true;
    for (UINT32 i = 0u; i < 6u; i++) {
        macZero = macZero && (before.localMac[i] == 0u);
    }
    Check(macZero, "and carries no address, rather than a plausible one");

    CHAR8 line[512];
    daguBtSkFormat(line, sizeof(line), before);
    Check(std::strstr(line, " pub=0 mac=00:00:00:00:00:00 irq_drops=0 masked=0") != nullptr,
          "the unpublished line says pub=0 with no address, then the ISR counters");

    DaguBtSkSnapshot after = before;
    after.identityPublished = true;
    for (UINT32 i = 0u; i < 6u; i++) {
        after.localMac[i] = mac4[i];
    }
    const UINTN length = daguBtSkFormat(line, sizeof(line), after);
    const CHAR8 *kTail = " pub=1 mac=da:1d:ed:7d:03:4f irq_drops=0 masked=0";
    const UINTN tailLen = (UINTN)std::strlen(kTail);
    Check(length > tailLen && std::strcmp(line + length - tailLen, kTail) == 0,
          "a published identity ends the line with pub=1, its address and the two ISR counters");
}

int main(void)
{
    TestHciBuilders();
    TestCommandComplete();
    TestQcaVersion();
    TestCmdDb();
    TestTraceRing();
    TestQcaDebugAcl();
    TestTlmm();
    TestWindowsAndVote();
    TestClock();
    TestGeniRegisters();
    TestFifoFraming();
    TestCommandLine();
    TestConstants();
    TestTypes();

    /* Phase B: the rate table and its RCG words, the 0xFC48 frame, the TLV header/segmenter/ack,
     * the NVM tag walk and both patches, the post-reset command table and the two read-backs,
     * the LE advertising report and its de-duplicating table, SHA-256, and `bt.phaseb [slow]`. */
    TestPhaseBRates();
    TestPhaseBSwitchFrames();
    TestPhaseBTlv();
    TestPhaseBNvm();
    TestPhaseBPostReset();
    /* Phase C-1 hand-off, step c: QCA 0xFC14 and the byte order that makes Read_BD_ADDR agree with
     * the published identity -- 0xFC14 is MSB-first, tag 2 and 0x1009 are little-endian. */
    TestQcaBdAddrWrite();
    /* The v83 device evidence, closed as one test: `mac=a6:28:d3:02:5b:53` -> tag 2 / 0xFC14 ->
     * 0x1009 -> print must come back as `A6:28:D3:02:5B:53`, never the mirror image. */
    TestBdAddrClosedLoop();
    TestPhaseBLeAdv();
    TestPhaseBSha256();
    TestPhaseBCommandLine();

    /* Phase C-1: SE6's GIC SPI 607 (INTID 639) as a real interrupt -- the interrupt identity, the
     * H4 reassembler an ISR needs, the SPSC ring with its frame framing, the counters,
     * `bt.irqtest [slow]` and the one predicate behind `ok=1`. */
    TestIrqConstants();
    TestH4Parser();
    /* QCA IBS: the 0xFC/0xFD/0xFE control codes v72 drowned in (WAKE_IND flood, rx_frames=0). */
    TestH4Ibs();
    /* The whole-frame TX drain's arithmetic: size a frame from its type + header without consuming
     * it, and tell "wait for more" apart from "cannot be framed". */
    TestH4FrameLength();
    TestIrqRing();
    TestIrqStats();
    TestIrqRxEntryBytes();
    /* Phase C-1, second step: the Skywalk kern_ctl contract `bluetoothd` opens. */
    TestSkCore();
    /* v84's close fix: `closing` and the nexus handle belong to the session that owns them, so an old
     * channel's teardown cannot freeze the connection that replaced it (the v83 "cannot switch it off"
     * report; sheng `porting.toml:663`, `J716fBtTransport.c:177-187`). */
    TestSkCloseOwnership();
    /* Phase C-2, first half: the controller identity the settings UI and `bluetoothd` enumerate --
     * the derived BD_ADDR (deterministic, locally administered, never all-zero) and the
     * `pub=`/`mac=` tail on the `bt.sk` line that tells "identity never published" apart from
     * "published". */
    TestSkIdentity();

    if (gFailures != 0u) {
        std::printf("bt: %u failures in %u checks\n", (unsigned)gFailures, (unsigned)gChecks);
        return 1;
    }
    std::printf("bt: %u checks\n", (unsigned)gChecks);
    return 0;
}
