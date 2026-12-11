/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* M5 Bluetooth Phase C-1, first step: the pure half of a kernel-resident SE6 HCI engine.
 *
 * Phase A/B own the wire: `bt.probe` brings SE6 (0x998000, GPIO 16-19 qup6) up and answers
 * EDL_PATCH_VER_REQ, `bt.phaseb` streams htbtfw20.tlv + htnv20.bin, carries the 3.2 Mbit/s switch
 * and scans BLE -- all of it by polling GENI registers. Phase C-1's only new hardware action is
 * D4 of `_work/modules/bluetooth/phase-c-design.md` §2: **SE6's GIC SPI 607 as a real interrupt**,
 * with the HCI frames reassembled by that ISR instead of a busy loop.
 *
 * This header is everything about that step that can be decided without hardware:
 *
 *   1. SPI 607 -> INTID 639 and the GENI interrupt bits the engine enables
 *      (`S_RX_FIFO_WATERMARK`, `S_RX_FIFO_LAST`, `M_CMD_DONE`) -- the three sources §5.1 lists;
 *   2. an H4 byte-stream reassembler for Event (0x04) / ACL (0x02) / SCO (0x03) -- with the
 *      declared-length check, the over-long refusal and the resync that follows it -- because an
 *      interrupt delivers *bytes*, not frames, and a 3.2 Mbit/s controller can put four frames in
 *      one FIFO drain;
 *   3. a single-producer/single-consumer byte ring plus the frame-prefix helpers an ISR producer
 *      and a thread consumer need (no lock, no allocation, wrap-around included);
 *   4. the counters `bt.irqtest` and `bt.status` print, and the one predicate that decides
 *      `ok=1` (`irq_count > 0 && poll_fallback == 0 && rx_frames > 0 && tx_frames > 0`);
 *   5. `bt.irqtest [slow]`'s argument and outcome vocabulary;
 *   6. declarations (only) of the kernel half in `DaguBtIrqTransport.cpp`. They are spelled with
 *      `types.h` types only -- no IOKit type reaches this header -- so the host test can include
 *      it and a caller that must not see IOKit still can.
 *
 * One thing the reassembler owns as of `v72`: QCA in-band sleep. The controller interleaves three
 * one-byte control codes with its H4 frames (0xFD WAKE_IND, 0xFC WAKE_ACK, 0xFE SLEEP_IND), and a
 * WAKE_IND it does not get answered means it never transmits the event it was asking about --
 * v72's `rx_bytes=50 rx_frames=0` with a perfect interrupt and fifty 0xFD in the sample window.
 * §3 recognises them at a frame boundary, answers WAKE_IND and absorbs the rest, so the engine
 * works whether or not the controller decides to use IBS (and its NVM patch says it should not:
 * stock htnv20.bin already has the IBS bit clear).
 *
 * Everything here is `static inline` and constexpr: `package/Bluetooth/tests/` drives it on the
 * host with -Wall -Wextra -Werror and ASan/UBSan, and the kernel half links the same code, so
 * the parser that a boot depends on is the parser the tests pin.
 *
 * Why the interrupt masks live here instead of reusing DaguBtCore.h's `DAGU_BT_S_RX_FIFO_*`:
 * this header must stay standalone (types.h only). DaguBtIrqTransport.cpp includes both and
 * static_asserts that every bit below equals the register definition, so a divergence is a
 * compile error rather than two opinions about the same hardware.
 */
#ifndef DAGU_BT_TRANSPORT_CORE_H
#define DAGU_BT_TRANSPORT_CORE_H

#include "types.h"

/* ---------------------------------------------------------------------------------------------
 * 1. SE6's interrupt: GIC SPI 607 == INTID 639.
 *
 * The number is not guessed: kona-qupv3.dtsi:85-87 gives qupv3_se6_4uart
 * `interrupts-extended = <GIC_SPI 607>, <&tlmm 19 0>` -- the first cell is the SPI (and the
 * wake-up line is watched on gpio19, i.e. RX, which is also how the pad roles in DaguBtCore.h
 * were settled). The GIC numbers SPIs from 32 (`ArmCpu.cpp` hands `armcpu_spi_attach()` the
 * *INTID*, not the DT cell), so the two constants below are one fact and must move together --
 * exactly the off-by-32 that would silently register a PPI instead of SE6's line.
 *
 * Trigger: level-high (the DT cell has no `IRQ_TYPE_EDGE_*` flag and the QUPv3 GENI line is a
 * level source), so the registration uses edge=false and the ISR must write IRQ_CLEAR before it
 * returns -- an unacknowledged level line re-enters forever.
 * ------------------------------------------------------------------------------------------- */
#define DAGU_BT_SE6_SPI   607u
#define DAGU_BT_SE6_INTID 639u
#define DAGU_BT_SPI_INTID(spi) ((spi) + 32u)

/* ---------------------------------------------------------------------------------------------
 * 2. GENI interrupt sources this engine enables.
 *
 * Two different registers are involved, and conflating them is the mistake that makes a real
 * interrupt either never fire or fire forever:
 *
 *   - GENI_M_IRQ_STATUS / GENI_S_IRQ_STATUS bits choose *sources*. `M_CMD_DONE` (primary bit 0)
 *     is the transmit sequencer finishing -- one interrupt per HCI frame after the polling path's
 *     START_TX. The two RX bits are what make an *incoming* byte reach the engine at all: the
 *     secondary sequencer raises RX_FIFO_WATERMARK when its FIFO reaches RX_WATERMARK_REG entries,
 *     and RX_FIFO_LAST when the read command ends (the stale counter in UART_RX_STALE_CNT ends it
 *     after 160 idle bit-times) -- which is also the only signal a four-byte Command Complete ever
 *     produces once the watermark is set for coalescing.
 *   - `SE_IRQ_EN` (0xe1c) is the *routing* bitmap that connects each block's line to the SE's GIC
 *     output. Its fields are GENI_M_IRQ_EN = BIT(2) and GENI_S_IRQ_EN = BIT(3)
 *     (include/linux/qcom-geni-se.h:275-276); qcom-geni-se.c:189-192 is the early-console path that
 *     sets exactly those two, and the FIFO-mode path writes 0xffffffff (qcom-geni-se.c:257). The
 *     polling path deliberately leaves it 0 (selectFifoMode() in DaguBtProbe.cpp): an unmasked GENI
 *     line with nobody to clear it is a storm. This engine is the one caller that has a handler, so
 *     it routes exactly the two blocks it services and no undocumented bit.
 * ------------------------------------------------------------------------------------------- */
#define DAGU_BT_IRQ_M_CMD_DONE          BIT(0)
#define DAGU_BT_IRQ_S_RX_FIFO_WATERMARK BIT(26)
#define DAGU_BT_IRQ_S_RX_FIFO_LAST      BIT(27)

#define DAGU_BT_IRQ_M_ENABLE  (DAGU_BT_IRQ_M_CMD_DONE)
#define DAGU_BT_IRQ_S_ENABLE  (DAGU_BT_IRQ_S_RX_FIFO_WATERMARK | DAGU_BT_IRQ_S_RX_FIFO_LAST)

/* SE_IRQ_EN fields -- routing, not status. Bit 2 connects the primary block's line, bit 3 the
 * secondary block's (include/linux/qcom-geni-se.h:275-276). They are deliberately *not* the status
 * bits above; DaguBtIrqTransport.cpp static_asserts that the two sets stay disjoint. */
#define DAGU_BT_IRQ_SE_ROUTE_M BIT(2)
#define DAGU_BT_IRQ_SE_ROUTE_S BIT(3)
#define DAGU_BT_IRQ_SE_ENABLE  (DAGU_BT_IRQ_SE_ROUTE_M | DAGU_BT_IRQ_SE_ROUTE_S)

/* The error bits the ISR accounts for and clears. They are not enabled as sources; a
 * level-triggered GENI status that already had them set would otherwise be re-reported on every
 * entry. Values are DaguBtCore.h's GENI_M_IRQ_STATUS bits. */
#define DAGU_BT_IRQ_M_ERRORS                                                              \
    (BIT(1) /* CMD_OVERRUN */ | BIT(2) /* ILLEGAL_CMD */ | BIT(3) /* CMD_FAILURE */ |      \
     BIT(4) /* CMD_CANCEL */ | BIT(5) /* CMD_ABORT */)

#define DAGU_BT_IRQ_CLEAR_ALL 0xffffffffu

/* RX watermark while the engine is attached. The polling path seeds one word (one byte per FIFO
 * entry) because it drains the FIFO on its own schedule; an interrupt handler wants the opposite
 * -- one interrupt per *group* of bytes, not per byte -- or a 3.2 Mbit/s answer to a 6-byte
 * command would cost dozens of GIC entries. Eight keeps a 15-byte event to two entries (8 + the
 * LAST flush) and still leaves a lone 4-byte event to be flushed by RX_FIFO_LAST at the stale
 * timeout (<= 1.4 ms at 115200, <= 50 us at 3.2 Mbit/s). The value the polling path is proven
 * with is restored on detach, so `bt.irqtest` leaves the link exactly as it found it. */
#define DAGU_BT_IRQ_RX_WATERMARK_IRQ    8u
#define DAGU_BT_IRQ_RX_WATERMARK_POLLED 1u

/* One RX drain pass, and the whole pass, are bounded: the ISR runs in the primary interrupt
 * context with the GIC line still masked behind it, so a FIFO status word that never settles must
 * not become a hang. 64 rounds is far more than the 32-entry RX FIFO can produce in one level. */
#define DAGU_BT_IRQ_DRAIN_ROUNDS 64u

/* How many acknowledge-then-drain passes one ISR entry makes. One is not enough: a byte can land
 * between a drain and the status read that follows it, and clearing that status without draining
 * what it announced leaves the entry sitting in the FIFO with no source left to report it -- v71's
 * `poll_fallback=1`. Four passes cover the few microseconds a 3.2 Mbit/s wire needs; anything the
 * passes leave behind keeps its status bit set and re-enters the level-high line, which is the
 * correct fallback. */
#define DAGU_BT_IRQ_ACK_ROUNDS 4u

/* GENI_RX_FIFO_STATUS's tail fields (`RX_LAST BIT(31)`, `RX_LAST_BYTE_VALID GENMASK(30, 28)`,
 * include/linux/soc/qcom/geni-se.h). RX_LAST marks the entry the secondary sequencer closed at the
 * end of a read command or at its stale timeout, and RX_LAST_BYTE_VALID says how many of that
 * entry's bytes are real.
 *
 * What the field means when it is ZERO is the rule v70/v71 got backwards, and the kernel's own
 * driver settles it: zero means the entry is FULL, not empty.
 *
 *   msm_geni_serial.c:1727-1730  (handle_rx_hs)
 *     rx_bytes = (msm_port->tx_fifo_width * (rx_fifo_wc - 1)) >> 3;
 *     rx_bytes += ((rx_last && rx_last_byte_valid) ? rx_last_byte_valid
 *                                                  : msm_port->tx_fifo_width >> 3);
 *   msm_geni_serial.c:1101-1107  (handle_rx_console)
 *     int bytes = 4;
 *     if (i == (rx_fifo_wc - 1)) { if (rx_last && rx_last_byte_valid) bytes = rx_last_byte_valid; }
 *
 * Both add a whole entry (four bytes at that driver's 4 x 8 packing) when the field is zero, and
 * only trim the last entry when the field says how many bytes it really holds. Neither ever treats
 * a FIFO entry as carrying nothing -- and it cannot: msm_geni_serial_handle_rx() (:1747-1757) reads
 * the FIFO only when RX_FIFO_WC is non-zero, and every entry it then reads yields at least one
 * byte. RX_FIFO_WC counts entries that hold data, so a "zero-byte entry" does not exist.
 *
 * Reading it the other way is exactly the v71 run (`tail_skipped=50 rx_bytes=0 rx_frames=0`, both
 * commands `rx-timeout`) against a controller that had answered `bt.phaseb` three seconds earlier:
 * at 1 x 8 packing every entry IS full, so every entry reports RX_LAST_BYTE_VALID == 0, and the
 * "empty tail" rule threw all 50 bytes the handler had already taken out of the FIFO on the floor.
 * The H4 reassembler never saw one of them, so no frame was ever completed and no answer matched. */
#define DAGU_BT_IRQ_RX_LAST                  BIT(31)
#define DAGU_BT_IRQ_RX_LAST_BYTE_VALID_SHIFT 28u
#define DAGU_BT_IRQ_RX_LAST_BYTE_VALID_MASK  0x7u

/* Bytes one RX FIFO entry holds: RX packing is 1 x 8 (DaguBtProbe.cpp configureUart writes
 * daguBtPackingConfig(8, 1, false)), so one entry is one byte. Named because the rule below is the
 * general one and this constant is what makes it yield exactly one byte at this packing. */
#define DAGU_BT_IRQ_RX_BYTES_PER_ENTRY 1u

/* How many bytes one RX FIFO entry yields, given the status word that described it. Never zero:
 * RX_LAST_BYTE_VALID only trims the last entry, and a zero there means "the whole entry is valid"
 * (see the citation above), while 1..7 means that many bytes -- clamped to the entry width. */
static inline UINT32 daguBtRxEntryBytes(UINT32 fifoStatus)
{
    const UINT32 valid = (fifoStatus >> DAGU_BT_IRQ_RX_LAST_BYTE_VALID_SHIFT) &
                         DAGU_BT_IRQ_RX_LAST_BYTE_VALID_MASK;
    if ((fifoStatus & DAGU_BT_IRQ_RX_LAST) == 0u || valid == 0u ||
        valid >= DAGU_BT_IRQ_RX_BYTES_PER_ENTRY) {
        return DAGU_BT_IRQ_RX_BYTES_PER_ENTRY;
    }
    return valid;
}

/* The first bytes the ISR actually took out of the RX FIFO, kept verbatim: a `bt.status` after a
 * failed run has to say *what* the handler read, not only how much. Sixteen is enough to tell a
 * phantom-zero stream (00 00 ...) from a mis-sampled one at a glance. */
#define DAGU_BT_IRQ_RX_SAMPLE_BYTES 16u

/* ---------------------------------------------------------------------------------------------
 * 3. H4 reassembly.
 *
 * The controller answers in H4 frames on this link: one type byte, then the packet's own header,
 * then exactly the parameter/data length that header declares. Only the command/ACL/SCO/event
 * four exist on UART; ISO (0x05) is not on this part's firmware and is refused like any other
 * non-H4 byte, because accepting a type whose length rules are not implemented is how a parser
 * invents frames that were never sent.
 *
 * Command (0x01) is accepted even though a controller never sends one: `bt.probe loopback` shorts
 * TX into RX inside the SE (SE_UART_LOOPBACK_CFG = 1), and the same state machine must be able to
 * frame the bytes it just wrote when that self-test runs through the interrupt path.
 * ------------------------------------------------------------------------------------------- */
#define DAGU_BT_H4_TYPE_COMMAND 0x01u
#define DAGU_BT_H4_TYPE_ACL     0x02u
#define DAGU_BT_H4_TYPE_SCO     0x03u
#define DAGU_BT_H4_TYPE_EVENT   0x04u

/* QCA in-band sleep (IBS), the three one-byte control codes that share this wire with H4 frames
 * and do not have an H4 type byte of their own (hci_qca.c:51-53):
 *
 *   0xFD HCI_IBS_WAKE_IND   the controller has something to send and asks to be acknowledged;
 *   0xFC HCI_IBS_WAKE_ACK   the acknowledgement, sent by whichever side answers a WAKE_IND;
 *   0xFE HCI_IBS_SLEEP_IND  "I am going to sleep" (hci_qca.c:382).
 *
 * They are not H4, so HUNT used to refuse all three as noise. On `v72` that made the whole link
 * read as dead while SPI 607 was perfect: `count=52 wakes=50 rx_bytes=50 rx_frames=0` and the
 * sample window was sixteen 0xFD bytes -- 50 WAKE_INDs, none of them answered, so the controller
 * never transmitted the HCI Event it was asking permission for. The reference board's port
 * (`J716fWcnProbe.cpp:678-690`) recognises 0xFD in its byte loop, answers 0xFC and swallows
 * 0xFC/0xFE; hci_qca.c:659-663 does the same from its IBS state machine. Note that the NVM patch
 * cannot prevent this: stock htnv20.bin tag 17 data[0] is 0x15, i.e. IBS bit 7 is *already* clear,
 * and the reference port still has to answer 0xFD after HCI_Reset
 * (J716fWcnProbe.cpp:1183-1190). Recognising the codes is therefore unconditional, not a
 * workaround for a wrong NVM byte.
 *
 * They may only be recognised at a frame boundary (HUNT): inside a payload a 0xFD byte is data. */
#define DAGU_BT_IBS_WAKE_IND  0xFDu
#define DAGU_BT_IBS_WAKE_ACK  0xFCu
#define DAGU_BT_IBS_SLEEP_IND 0xFEu

#define DAGU_BT_H4_HEADER_MAX        4u /* ACL's handle(2) + dlen(2) */
#define DAGU_BT_H4_MAX_EVENT_PAYLOAD 255u
#define DAGU_BT_H4_MAX_SCO_PAYLOAD   255u
#define DAGU_BT_H4_MAX_CMD_PAYLOAD   255u
/* BT Core 5.2 lets an ACL fragment carry up to 65535 bytes, but no controller's HCI buffer on
 * this part exceeds 1021 and the host transport only ever hands over one fragment at a time.
 * 1024 is the ceiling this engine accepts; a longer declared length is refused (see feed()). */
#define DAGU_BT_H4_MAX_ACL_PAYLOAD 1024u

#define DAGU_BT_H4_MAX_PAYLOAD DAGU_BT_H4_MAX_ACL_PAYLOAD
#define DAGU_BT_H4_MAX_FRAME   (1u + DAGU_BT_H4_HEADER_MAX + DAGU_BT_H4_MAX_PAYLOAD) /* 1029 */

/* Parser states. `HUNT` is also the state after a completed frame, so the next byte starts a new
 * one without any bookkeeping by the caller. */
#define DAGU_BT_H4_STAGE_HUNT    0u
#define DAGU_BT_H4_STAGE_HEADER  1u
#define DAGU_BT_H4_STAGE_PAYLOAD 2u

/* What daguBtH4Feed() did with one byte. The caller (the ISR) only has to act on FRAME (push it
 * to the ring), on the two refusals (count a drop) and on IBS (answer/absorb a control code). */
enum DaguBtH4FeedResult : UINT32 {
    DAGU_BT_H4_CONSUMED = 0, /* byte belongs to a frame that is not complete yet */
    DAGU_BT_H4_FRAME = 1,    /* a complete H4 frame is in parser->frame / parser->frameLen */
    DAGU_BT_H4_DROPPED = 2,  /* byte is not an H4 type (or follows a corrupt frame): discarded */
    DAGU_BT_H4_OVERRUN = 3,  /* the header declared a length this engine refuses: frame abandoned */
    DAGU_BT_H4_IBS = 4,      /* an IBS control code (0xFC/0xFD/0xFE) met at a frame boundary:
                              * absorbed, never a drop; parser->ibs says which one */
};

/* Is this byte one of the three QCA IBS control codes rather than an H4 type? Only meaningful at a
 * frame boundary; inside a payload the same values are ordinary data. Exported so the probe's
 * polled reader (DaguBtProbe.cpp uartReadBytes/readHciEvent) makes the same decision as HUNT. */
static inline BOOL daguBtH4IsIbsCode(UINT8 byte)
{
    return (byte == DAGU_BT_IBS_WAKE_IND || byte == DAGU_BT_IBS_WAKE_ACK ||
            byte == DAGU_BT_IBS_SLEEP_IND)
               ? true
               : false;
}

/* Is this ACL frame the QCA controller's own debug/log channel rather than Bluetooth traffic?
 *
 * The controller interleaves its firmware log on connection handle 0xEDC: an H4 ACL packet
 * (`type` 0x02) whose handle field is 0xEDC. The reference board's port filters exactly this and
 * never hands it to the stack --
 * `refs/other/SM8150_UniXNU-j716f-Denis0x00/package/wireless/J716fWcnProbe.cpp:2286-2293`
 * (the 0x02 branch, its little-endian handle decode, and `dropQcaLog = (handle == 0x2EDCu);`):
 *
 *     total   = 5u + alen;
 *     handle  = peek(1) | (peek(2) << 8);   // little-endian, low byte first
 *     dropQcaLog = (handle == 0x2EDCu);
 *
 * i.e. the reference compares the *whole* 16-bit word against 0x2EDC, where the high nibble of
 * byte 2 (0x2) is the ACL flags field (PB=1/BC=0, a continuing fragment). The 12-bit handle is
 * therefore 0xEDC and the flags happen to be 2 on the frames that board sees.
 *
 * This predicate accepts both spellings, because the flags are not part of the identity:
 *   - `(frame[1] | ((frame[2] & 0x0F) << 8)) == 0x0EDC` -- handle 0xEDC with any PB/BC flags
 *     (the 0x0F mask is exactly the handle's 12 bits), and
 *   - `(frame[1] | (frame[2] << 8)) == 0x2EDC` -- the reference's literal word, kept so a board
 *     that emits flags 2 is still recognised by the exact test the reference wrote.
 * Both are needed: the second alone misses a debug frame with other flags, and dropping the second
 * would silently stop matching the reference the v84/v85 pairing runs were compared against.
 *
 * `len >= 3` because only the handle is read; a frame shorter than that cannot carry one. Pure
 * logic, no hardware state, so the host test pins it (package/Bluetooth/tests/). */
static inline BOOL daguBtIsQcaDebugAcl(const UINT8 *frame, UINT32 len)
{
    if (frame == nullptr || len < 3u || frame[0] != DAGU_BT_H4_TYPE_ACL) {
        return false;
    }
    const UINT32 handle12 = (UINT32)frame[1] | (((UINT32)frame[2] & 0x0Fu) << 8);
    const UINT32 literal = (UINT32)frame[1] | ((UINT32)frame[2] << 8);
    return (handle12 == 0x0EDCu || literal == 0x2EDCu) ? true : false;
}

struct DaguBtH4Parser {
    UINT32 stage;
    UINT8  type;
    UINT8  header[DAGU_BT_H4_HEADER_MAX];
    UINT32 headerBytes; /* how many header bytes this type has */
    UINT32 headerHave;
    UINT32 payloadBytes; /* how many the header declared */
    UINT32 payloadHave;
    UINT32 frameLen; /* bytes currently in frame[] */
    UINT8  frame[DAGU_BT_H4_MAX_FRAME];
    /* The last IBS control code seen at a frame boundary, valid only when the feed that set it
     * returned DAGU_BT_H4_IBS. It is never part of frame[]. */
    UINT8  ibs;
    /* Diagnostics, counted here so the ISR never has to: one per resync, and the bytes that
     * resync threw away. `bt.status` reports them as rx_drops. */
    UINT32 drops;
    UINT32 droppedBytes;
};

/* The H4 header length for a type byte, or 0 when the byte cannot start a frame. */
static inline UINT32 daguBtH4HeaderBytesFor(UINT8 type)
{
    switch (type) {
    case DAGU_BT_H4_TYPE_COMMAND:
        return 3u; /* opcode(2) + plen(1) */
    case DAGU_BT_H4_TYPE_ACL:
        return 4u; /* handle(2) + dlen(2) */
    case DAGU_BT_H4_TYPE_SCO:
        return 3u; /* handle(2) + dlen(1) */
    case DAGU_BT_H4_TYPE_EVENT:
        return 2u; /* event code(1) + plen(1) */
    default:
        return 0u;
    }
}

/* The longest payload each type is allowed, i.e. the sanity bound on the header's own count. */
static inline UINT32 daguBtH4MaxPayload(UINT8 type)
{
    switch (type) {
    case DAGU_BT_H4_TYPE_COMMAND:
        return DAGU_BT_H4_MAX_CMD_PAYLOAD;
    case DAGU_BT_H4_TYPE_ACL:
        return DAGU_BT_H4_MAX_ACL_PAYLOAD;
    case DAGU_BT_H4_TYPE_SCO:
        return DAGU_BT_H4_MAX_SCO_PAYLOAD;
    case DAGU_BT_H4_TYPE_EVENT:
        return DAGU_BT_H4_MAX_EVENT_PAYLOAD;
    default:
        return 0u;
    }
}

/* Decode the declared payload length out of a header this type defines. The caller has already
 * collected exactly daguBtH4HeaderBytesFor(type) bytes, so every index below is in range. */
static inline UINT32 daguBtH4PayloadLength(UINT8 type, const UINT8 *header)
{
    switch (type) {
    case DAGU_BT_H4_TYPE_COMMAND:
        return header[2];
    case DAGU_BT_H4_TYPE_ACL:
        return (UINT32)header[2] | ((UINT32)header[3] << 8);
    case DAGU_BT_H4_TYPE_SCO:
        return header[2];
    case DAGU_BT_H4_TYPE_EVENT:
        return header[1];
    default:
        return 0u;
    }
}

/* Peek one H4 frame's *total* length (type byte + header + payload) without consuming it, for the
 * TX side, which has a byte FIFO in front of the UART and must hand it one whole frame at a time.
 *
 * `bytes` is the frame's first `have` bytes (type first). The return is the whole frame's length and
 * `*needed` is set to the same value; 0 means "not decidable yet" (or un-framed), and `*needed`
 * says which:
 *   - `needed > have`  the caller should wait for more bytes (it is a header split across two
 *                       writes: the frame is legal, the peek just cannot see the payload length
 *                       yet);
 *   - `needed == 0`    the byte cannot start a frame, or declares more payload than this engine
 *                       holds: the stream is un-framed and the caller should drop one byte and
 *                       re-peek, never send a half frame.
 *
 * This is the same arithmetic daguBtH4Feed() uses (daguBtH4HeaderBytesFor / daguBtH4PayloadLength /
 * daguBtH4MaxPayload) so the reassembler and the sender cannot disagree about where a frame ends.
 * A zero-length payload completes on its last header byte, exactly as in the parser. */
static inline UINT32 daguBtH4FrameLength(const UINT8 *bytes, UINT32 have, UINT32 *needed)
{
    if (needed != nullptr) {
        *needed = 1u; /* at minimum the type byte decides whether this is a frame at all */
    }
    if (bytes == nullptr || have == 0u) {
        return 0u;
    }
    const UINT32 headerBytes = daguBtH4HeaderBytesFor(bytes[0]);
    if (headerBytes == 0u) {
        if (needed != nullptr) {
            *needed = 0u; /* not an H4 type: no amount of waiting will frame it */
        }
        return 0u;
    }
    const UINT32 headerTotal = 1u + headerBytes;
    if (have < headerTotal) {
        if (needed != nullptr) {
            *needed = headerTotal;
        }
        return 0u;
    }
    const UINT32 payloadBytes = daguBtH4PayloadLength(bytes[0], bytes + 1u);
    if (payloadBytes > daguBtH4MaxPayload(bytes[0]) ||
        headerTotal + payloadBytes > DAGU_BT_H4_MAX_FRAME) {
        if (needed != nullptr) {
            *needed = 0u; /* declared more than this engine holds: refuse, do not wait */
        }
        return 0u;
    }
    const UINT32 total = headerTotal + payloadBytes;
    if (needed != nullptr) {
        *needed = total;
    }
    return total;
}
static inline VOID daguBtH4Reset(DaguBtH4Parser *parser)
{
    if (parser == nullptr) {
        return;
    }
    parser->stage = DAGU_BT_H4_STAGE_HUNT;
    parser->type = 0u;
    parser->headerBytes = 0u;
    parser->headerHave = 0u;
    parser->payloadBytes = 0u;
    parser->payloadHave = 0u;
    parser->frameLen = 0u;
    parser->ibs = 0u;
    parser->drops = 0u;
    parser->droppedBytes = 0u;
}

/* Feed one received byte. Returns FRAME exactly once per frame, with the reassembled bytes in
 * `parser->frame` (type byte included, payload last) and `frameLen` valid until the next feed.
 *
 * The two refusals matter as much as the success path:
 *   - a byte that is not one of the four types cannot start a frame, so it is dropped and the
 *     parser keeps hunting. That is the whole resync mechanism: a stream that lost byte alignment
 *     (a torn read, a missed FIFO entry, noise on the wire) recovers on the next byte that can
 *     start a frame instead of mis-framing everything that follows;
 *   - a header that declares more than its type allows is not a frame this engine can hold, so
 *     the collected bytes are discarded and the parser hunts again. The alternative -- trusting
 *     the header and running off the end of frame[] -- is the one mistake that would turn a bad
 *     byte into an ISR writing past a static buffer.
 *
 * A zero-length payload completes on the header byte itself: Command Complete carries parameters,
 * but an event with plen 0 (and a command with plen 0) is legal and must not strand the parser
 * waiting for a byte that will never come.
 */
static inline UINT32 daguBtH4Feed(DaguBtH4Parser *parser, UINT8 byte)
{
    if (parser == nullptr) {
        return DAGU_BT_H4_DROPPED;
    }

    switch (parser->stage) {
    case DAGU_BT_H4_STAGE_HUNT: {
        /* QCA IBS first: at a frame boundary 0xFC/0xFD/0xFE is a sleep/wake control code, not an
         * H4 type and not noise. It is reported, not counted as a drop, and it leaves the parser
         * hunting so the frame that follows starts at the next byte. v72's 50 x 0xFD came through
         * exactly here and were all thrown away as 0xff-class noise. */
        if (daguBtH4IsIbsCode(byte)) {
            parser->ibs = byte;
            return DAGU_BT_H4_IBS;
        }
        const UINT32 headerBytes = daguBtH4HeaderBytesFor(byte);
        if (headerBytes == 0u) {
            parser->drops++;
            parser->droppedBytes++;
            return DAGU_BT_H4_DROPPED;
        }
        parser->type = byte;
        parser->frame[0] = byte;
        parser->frameLen = 1u;
        parser->headerBytes = headerBytes;
        parser->headerHave = 0u;
        parser->payloadBytes = 0u;
        parser->payloadHave = 0u;
        parser->stage = DAGU_BT_H4_STAGE_HEADER;
        return DAGU_BT_H4_CONSUMED;
    }
    case DAGU_BT_H4_STAGE_HEADER: {
        parser->header[parser->headerHave++] = byte;
        parser->frame[parser->frameLen++] = byte;
        if (parser->headerHave < parser->headerBytes) {
            return DAGU_BT_H4_CONSUMED;
        }
        const UINT32 payloadBytes = daguBtH4PayloadLength(parser->type, parser->header);
        if (payloadBytes > daguBtH4MaxPayload(parser->type) ||
            (1u + parser->headerBytes + payloadBytes) > DAGU_BT_H4_MAX_FRAME) {
            parser->drops++;
            parser->droppedBytes += parser->frameLen;
            parser->stage = DAGU_BT_H4_STAGE_HUNT;
            parser->frameLen = 0u;
            return DAGU_BT_H4_OVERRUN;
        }
        parser->payloadBytes = payloadBytes;
        if (payloadBytes == 0u) {
            parser->stage = DAGU_BT_H4_STAGE_HUNT;
            return DAGU_BT_H4_FRAME;
        }
        parser->stage = DAGU_BT_H4_STAGE_PAYLOAD;
        return DAGU_BT_H4_CONSUMED;
    }
    case DAGU_BT_H4_STAGE_PAYLOAD:
        /* frameLen is provably < DAGU_BT_H4_MAX_FRAME here: the header check above bounded the
         * whole frame, and every payload byte takes exactly one slot. */
        parser->frame[parser->frameLen++] = byte;
        parser->payloadHave++;
        if (parser->payloadHave < parser->payloadBytes) {
            return DAGU_BT_H4_CONSUMED;
        }
        parser->stage = DAGU_BT_H4_STAGE_HUNT;
        return DAGU_BT_H4_FRAME;
    default:
        /* Only reachable if somebody wrote a stage value by hand; recover instead of looping. */
        daguBtH4Reset(parser);
        parser->drops++;
        parser->droppedBytes++;
        return DAGU_BT_H4_DROPPED;
    }
}

/* What a fed byte means to the engine's counters, decided in one place so the ISR and the host
 * tests exercise the same mapping: which counter to bump and whether one 0xFC WAKE_ACK has to go
 * back. `daguBtH4Feed()` stays a pure parser; this is the engine's policy on top of it. */
enum DaguBtH4IntakeKind : UINT32 {
    DAGU_BT_H4_INTAKE_NONE = 0,      /* mid-frame byte: nothing to do */
    DAGU_BT_H4_INTAKE_FRAME = 1,     /* push parser->frame[0..frameLen) to the ring, rx_frames++ */
    DAGU_BT_H4_INTAKE_DROPPED = 2,   /* rx_drops++ (a refused byte, or a refused header) */
    DAGU_BT_H4_INTAKE_IBS_WAKE = 3,  /* 0xFD: ibs_wake++, answer one 0xFC from thread context */
    DAGU_BT_H4_INTAKE_IBS_SLEEP = 4, /* 0xFE: ibs_sleep++, the controller is going to sleep */
    DAGU_BT_H4_INTAKE_IBS_ACK = 5,   /* 0xFC: ibs_ack_rx++, our own WAKE_IND was acknowledged */
};

static inline UINT32 daguBtH4IntakeKind(const DaguBtH4Parser *parser, UINT32 feedResult)
{
    if (feedResult == (UINT32)DAGU_BT_H4_FRAME) {
        return (UINT32)DAGU_BT_H4_INTAKE_FRAME;
    }
    if (feedResult == (UINT32)DAGU_BT_H4_DROPPED || feedResult == (UINT32)DAGU_BT_H4_OVERRUN) {
        return (UINT32)DAGU_BT_H4_INTAKE_DROPPED;
    }
    if (feedResult == (UINT32)DAGU_BT_H4_IBS) {
        if (parser != nullptr && parser->ibs == DAGU_BT_IBS_WAKE_IND) {
            return (UINT32)DAGU_BT_H4_INTAKE_IBS_WAKE;
        }
        if (parser != nullptr && parser->ibs == DAGU_BT_IBS_SLEEP_IND) {
            return (UINT32)DAGU_BT_H4_INTAKE_IBS_SLEEP;
        }
        return (UINT32)DAGU_BT_H4_INTAKE_IBS_ACK;
    }
    return (UINT32)DAGU_BT_H4_INTAKE_NONE;
}

/* ---------------------------------------------------------------------------------------------
 * 4. The byte ring.
 *
 * Single producer / single consumer, no lock: the producer (the SPI 607 ISR) only ever advances
 * `head`, the consumer (the thread inside `bt.irqtest`) only ever advances `tail`, and the free
 * running counters mean wrap-around is a plain subtraction rather than a branch. Ordering is the
 * standard one -- the data write is published by a release store to `head` and observed through
 * an acquire load -- so the consumer can never see a slot the producer has not filled yet, and
 * the producer can never overwrite a slot the consumer has not read.
 *
 * capacity must be a power of two (the mask is capacity - 1); `daguBtRingInit` rounds nothing,
 * it documents the requirement and the test pins it with a wrap-around case.
 * ------------------------------------------------------------------------------------------- */
#define DAGU_BT_IRQ_RING_BYTES  4096u
#define DAGU_BT_IRQ_FRAME_PREFIX 2u /* little-endian frame length in front of each slot */

struct DaguBtRing {
    UINT8 *bytes;
    UINT32 capacity; /* power of two, <= 0x80000000 */
    volatile UINT32 head; /* producer-owned byte counter */
    volatile UINT32 tail; /* consumer-owned byte counter */
};

static inline VOID daguBtRingInit(DaguBtRing *ring, UINT8 *bytes, UINT32 capacity)
{
    if (ring == nullptr) {
        return;
    }
    ring->bytes = bytes;
    ring->capacity = capacity;
    ring->head = 0u;
    ring->tail = 0u;
}

static inline UINT32 daguBtRingUsed(const DaguBtRing *ring)
{
    if (ring == nullptr || ring->bytes == nullptr) {
        return 0u;
    }
    return __atomic_load_n(&ring->head, __ATOMIC_ACQUIRE) -
           __atomic_load_n(&ring->tail, __ATOMIC_ACQUIRE);
}

static inline UINT32 daguBtRingFree(const DaguBtRing *ring)
{
    if (ring == nullptr || ring->bytes == nullptr) {
        return 0u;
    }
    return ring->capacity - daguBtRingUsed(ring);
}

/* Copy up to `length` bytes in; returns how many actually fit (short on a full ring, never
 * blocks, never overruns). */
static inline UINT32 daguBtRingPut(DaguBtRing *ring, const UINT8 *src, UINT32 length)
{
    if (ring == nullptr || ring->bytes == nullptr || src == nullptr || length == 0u) {
        return 0u;
    }
    const UINT32 head = __atomic_load_n(&ring->head, __ATOMIC_RELAXED);
    const UINT32 tail = __atomic_load_n(&ring->tail, __ATOMIC_ACQUIRE);
    const UINT32 freeBytes = ring->capacity - (head - tail);
    const UINT32 count = (length < freeBytes) ? length : freeBytes;
    const UINT32 mask = ring->capacity - 1u;
    for (UINT32 i = 0u; i < count; i++) {
        ring->bytes[(head + i) & mask] = src[i];
    }
    __atomic_store_n(&ring->head, head + count, __ATOMIC_RELEASE);
    return count;
}

/* Copy up to `length` bytes out; returns how many were available. */
static inline UINT32 daguBtRingGet(DaguBtRing *ring, UINT8 *dst, UINT32 length)
{
    if (ring == nullptr || ring->bytes == nullptr || dst == nullptr || length == 0u) {
        return 0u;
    }
    const UINT32 tail = __atomic_load_n(&ring->tail, __ATOMIC_RELAXED);
    const UINT32 head = __atomic_load_n(&ring->head, __ATOMIC_ACQUIRE);
    const UINT32 used = head - tail;
    const UINT32 count = (length < used) ? length : used;
    const UINT32 mask = ring->capacity - 1u;
    for (UINT32 i = 0u; i < count; i++) {
        dst[i] = ring->bytes[(tail + i) & mask];
    }
    __atomic_store_n(&ring->tail, tail + count, __ATOMIC_RELEASE);
    return count;
}

/* ---------------------------------------------------------------------------------------------
 * 5. Frames in the ring.
 *
 * Each frame is stored as `{le16 length}{length bytes}`, published with a single release store so
 * a consumer can never observe a prefix without its payload. That is why these two helpers do the
 * byte shuffling themselves instead of calling daguBtRingPut() twice: two publishes would make a
 * half-arrived frame visible.
 * ------------------------------------------------------------------------------------------- */
static inline BOOL daguBtIrqRingHasFrame(const DaguBtRing *ring)
{
    return daguBtRingUsed(ring) >= DAGU_BT_IRQ_FRAME_PREFIX;
}

/* Push one complete H4 frame; returns its length, or 0 when the ring has no room for the whole
 * frame (the caller counts that as rx_drops and drops it -- a partial frame is worse than none). */
static inline UINT32 daguBtIrqPushFrame(DaguBtRing *ring, const UINT8 *frame, UINT32 length)
{
    if (ring == nullptr || ring->bytes == nullptr || frame == nullptr || length == 0u ||
        length > DAGU_BT_H4_MAX_FRAME) {
        return 0u;
    }
    const UINT32 need = length + DAGU_BT_IRQ_FRAME_PREFIX;
    const UINT32 head = __atomic_load_n(&ring->head, __ATOMIC_RELAXED);
    const UINT32 tail = __atomic_load_n(&ring->tail, __ATOMIC_ACQUIRE);
    if ((ring->capacity - (head - tail)) < need) {
        return 0u;
    }
    const UINT32 mask = ring->capacity - 1u;
    ring->bytes[head & mask] = (UINT8)(length & 0xffu);
    ring->bytes[(head + 1u) & mask] = (UINT8)((length >> 8) & 0xffu);
    for (UINT32 i = 0u; i < length; i++) {
        ring->bytes[(head + DAGU_BT_IRQ_FRAME_PREFIX + i) & mask] = frame[i];
    }
    __atomic_store_n(&ring->head, head + need, __ATOMIC_RELEASE);
    return length;
}

/* Pop one frame into `out`; returns its length, 0 when there is nothing complete to pop.
 *
 * Two refusals, deliberately different, because they mean different things:
 *
 *   - a prefix that cannot be honoured at all (zero length, longer than an H4 frame could ever be,
 *     or longer than what the ring actually holds) means the byte stream itself is un-framed -- a
 *     producer bug. The only safe recovery is to discard everything queued, which is what happens
 *     (and it is not counted as an rx_drop: it is not a wire event);
 *   - a frame that is real but taller than the *caller's* buffer is skipped by itself and the ring
 *     is left alone. Truncating it would hand out half a frame; clearing the ring (what this used
 *     to do) let one oversized frame destroy every frame behind it -- with the 260-byte staging
 *     buffer that was every ACL packet, i.e. the v82 pairing failure. The next call gets the frame
 *     behind it, and a caller that wants every frame sizes its buffer to DAGU_BT_H4_MAX_FRAME. */
static inline UINT32 daguBtIrqPopFrame(DaguBtRing *ring, UINT8 *out, UINT32 capacity)
{
    if (ring == nullptr || ring->bytes == nullptr || out == nullptr) {
        return 0u;
    }
    const UINT32 tail = __atomic_load_n(&ring->tail, __ATOMIC_RELAXED);
    const UINT32 head = __atomic_load_n(&ring->head, __ATOMIC_ACQUIRE);
    const UINT32 used = head - tail;
    if (used < DAGU_BT_IRQ_FRAME_PREFIX) {
        return 0u;
    }
    const UINT32 mask = ring->capacity - 1u;
    const UINT32 length = (UINT32)ring->bytes[tail & mask] |
                          ((UINT32)ring->bytes[(tail + 1u) & mask] << 8);
    if (length == 0u || length > DAGU_BT_H4_MAX_FRAME ||
        used < (length + DAGU_BT_IRQ_FRAME_PREFIX)) {
        /* A prefix that cannot be honoured at all (zero length, beyond an H4 frame, or still being
         * written): the stream is unusable and the only recovery is to discard everything queued. */
        __atomic_store_n(&ring->tail, head, __ATOMIC_RELEASE);
        return 0u;
    }
    if (capacity < length) {
        /* The frame is real but taller than the caller's buffer: skip exactly it and leave the rest
         * of the ring alone. Truncating it would hand out half a frame, and clearing the whole ring
         * (what this used to do) lets one oversized frame destroy every frame behind it -- with a
         * 260-byte staging buffer that was every ACL packet, which is the v82 pairing failure. */
        __atomic_store_n(&ring->tail, tail + DAGU_BT_IRQ_FRAME_PREFIX + length, __ATOMIC_RELEASE);
        return 0u;
    }
    for (UINT32 i = 0u; i < length; i++) {
        out[i] = ring->bytes[(tail + DAGU_BT_IRQ_FRAME_PREFIX + i) & mask];
    }
    __atomic_store_n(&ring->tail, tail + DAGU_BT_IRQ_FRAME_PREFIX + length, __ATOMIC_RELEASE);
    return length;
}

/* ---------------------------------------------------------------------------------------------
 * 6. Counters.
 *
 * Every field is written by the ISR and read by the thread, so every access goes through
 * `__atomic_*`; `volatile` is only there so a raw read in a debugger shows something current.
 * `poll_fallback` is the honest half of the C-1 acceptance: it counts bytes that were sitting in
 * the RX FIFO when the GIC entry counter had not moved for a whole wait slice (see
 * dagu_bt_irq_wait_frame()). If it is ever non-zero the interrupt is not carrying the link and
 * `ok=1` is refused, which is the `_work/modules/bluetooth/phase-c-design.md` §4 R4 stop-loss.
 * The count is observational on purpose -- the parser and the ring are single-producer (the ISR),
 * so a thread-context drain would feed them concurrently and could tear the reassembly state.
 * ------------------------------------------------------------------------------------------- */
struct DaguBtIrqStats {
    volatile UINT32 irq_count;    /* GIC entries (compare with armcpu_spi_count) */
    volatile UINT32 wakes;        /* thread_wakeup broadcasts from the ISR */
    volatile UINT32 rx_bytes;     /* bytes the ISR took out of the RX FIFO */
    volatile UINT32 rx_frames;    /* complete H4 frames the parser produced in the ISR */
    volatile UINT32 tx_bytes;     /* bytes handed to the TX backend */
    volatile UINT32 tx_frames;    /* frames handed to the TX backend */
    volatile UINT32 rx_drops;     /* bytes/frames the parser refused or the ring could not hold */
    volatile UINT32 poll_fallback;/* bytes a thread found waiting in the RX FIFO while the entry
                                   * counter had not moved for a whole wait slice -- arrived, and no
                                   * interrupt reported them (must stay 0; a non-zero value refuses
                                   * `ok=1` -- the R4 stop-loss, measured) */
    volatile UINT32 errors;       /* GENI error bits seen in M_IRQ_STATUS */
    volatile UINT32 rearm;        /* read commands re-armed from the ISR after RX_FIFO_LAST */
    volatile UINT32 rearm_blocked;/* RX_FIFO_LAST seen while the read command was still active: the
                                   * sequencer keeps RFR open, so there was nothing to re-arm. This
                                   * is what `rearm=0` on a run that took RX interrupts means --
                                   * not "the handler never ran" */
    volatile UINT32 masked;       /* 1 = the storm guard mask this line */
    volatile UINT32 spurious;     /* entries with no status bit and no byte */
    volatile UINT32 last_m_irq;
    volatile UINT32 last_s_irq;
    /* QCA IBS, the three control codes that share the wire with H4 frames (DaguBtTransportCore.h
     * §3). They are not H4 and are not drops: `v72`'s `rx_bytes=50 rx_frames=0 rx_drops=50` was
     * exactly these bytes being counted as noise. Now they are counted for what they are, and
     * `ibs_ack` is the number of 0xFC the engine actually wrote back. */
    volatile UINT32 ibs_wake;   /* 0xFD WAKE_IND received (each one needs a 0xFC) */
    volatile UINT32 ibs_sleep;  /* 0xFE SLEEP_IND received */
    volatile UINT32 ibs_ack;    /* 0xFC WAKE_ACK this engine sent */
    volatile UINT32 ibs_ack_rx; /* 0xFC received (an answer to a WAKE_IND we sent) */
    volatile UINT32 ibs_wake_tx;/* 0xFD this engine sent to wake a sleeping controller */
    /* Publication order: the bytes are written, then rx_sample_len is release-stored. Only the ISR
     * ever appends, and only the first DAGU_BT_IRQ_RX_SAMPLE_BYTES bytes are kept. */
    volatile UINT32 rx_sample_len;
    volatile UINT8  rx_sample[DAGU_BT_IRQ_RX_SAMPLE_BYTES];
};

/* A plain snapshot of the above, so a console command prints one consistent set of numbers. */
struct DaguBtIrqSnapshot {
    UINT32 irq_count;
    UINT32 wakes;
    UINT32 rx_bytes;
    UINT32 rx_frames;
    UINT32 tx_bytes;
    UINT32 tx_frames;
    UINT32 rx_drops;
    UINT32 poll_fallback;
    UINT32 errors;
    UINT32 rearm;
    UINT32 masked;
    UINT32 spurious;
    UINT32 rearm_blocked;
    UINT32 last_m_irq;
    UINT32 last_s_irq;
    UINT32 ibs_wake;
    UINT32 ibs_sleep;
    UINT32 ibs_ack;
    UINT32 ibs_ack_rx;
    UINT32 ibs_wake_tx;
    UINT32 rx_sample_len;
    UINT8  rx_sample[DAGU_BT_IRQ_RX_SAMPLE_BYTES];
};

static inline VOID daguBtIrqStatsBump(volatile UINT32 *field, UINT32 add)
{
    if (field != nullptr && add != 0u) {
        __atomic_add_fetch(field, add, __ATOMIC_RELAXED);
    }
}

static inline VOID daguBtIrqStatsClear(DaguBtIrqStats *stats)
{
    if (stats == nullptr) {
        return;
    }
    volatile UINT32 *const fields[] = {
        &stats->irq_count,  &stats->wakes,     &stats->rx_bytes,      &stats->rx_frames,
        &stats->tx_bytes,   &stats->tx_frames, &stats->rx_drops,      &stats->poll_fallback,
        &stats->errors,     &stats->rearm,     &stats->rearm_blocked,
        &stats->masked,     &stats->spurious,  &stats->last_m_irq,    &stats->last_s_irq,
        &stats->ibs_wake,   &stats->ibs_sleep, &stats->ibs_ack,
        &stats->ibs_ack_rx, &stats->ibs_wake_tx,
    };
    for (UINT32 i = 0u; i < (UINT32)(sizeof(fields) / sizeof(fields[0])); i++) {
        __atomic_store_n(fields[i], 0u, __ATOMIC_RELEASE);
    }
    /* The sample window is zeroed too, so a run that never reaches the ISR prints 16 zeros rather
     * than the previous run's bytes. */
    for (UINT32 i = 0u; i < DAGU_BT_IRQ_RX_SAMPLE_BYTES; i++) {
        stats->rx_sample[i] = 0u;
    }
    __atomic_store_n(&stats->rx_sample_len, 0u, __ATOMIC_RELEASE);
}

/* Append one ISR-received byte to the sample window; the seventeenth and later are ignored. The
 * length is the release store, so a reader that sees N bytes can trust bytes 0..N-1. */
static inline VOID daguBtIrqSampleRecord(DaguBtIrqStats *stats, UINT8 byte)
{
    if (stats == nullptr) {
        return;
    }
    const UINT32 have = __atomic_load_n(&stats->rx_sample_len, __ATOMIC_RELAXED);
    if (have >= DAGU_BT_IRQ_RX_SAMPLE_BYTES) {
        return;
    }
    stats->rx_sample[have] = byte;
    __atomic_store_n(&stats->rx_sample_len, have + 1u, __ATOMIC_RELEASE);
}

static inline VOID daguBtIrqSnapshotRead(const DaguBtIrqStats *stats, DaguBtIrqSnapshot *out)
{
    if (stats == nullptr || out == nullptr) {
        return;
    }
    out->irq_count = __atomic_load_n(&stats->irq_count, __ATOMIC_ACQUIRE);
    out->wakes = __atomic_load_n(&stats->wakes, __ATOMIC_ACQUIRE);
    out->rx_bytes = __atomic_load_n(&stats->rx_bytes, __ATOMIC_ACQUIRE);
    out->rx_frames = __atomic_load_n(&stats->rx_frames, __ATOMIC_ACQUIRE);
    out->tx_bytes = __atomic_load_n(&stats->tx_bytes, __ATOMIC_ACQUIRE);
    out->tx_frames = __atomic_load_n(&stats->tx_frames, __ATOMIC_ACQUIRE);
    out->rx_drops = __atomic_load_n(&stats->rx_drops, __ATOMIC_ACQUIRE);
    out->poll_fallback = __atomic_load_n(&stats->poll_fallback, __ATOMIC_ACQUIRE);
    out->errors = __atomic_load_n(&stats->errors, __ATOMIC_ACQUIRE);
    out->rearm = __atomic_load_n(&stats->rearm, __ATOMIC_ACQUIRE);
    out->masked = __atomic_load_n(&stats->masked, __ATOMIC_ACQUIRE);
    out->spurious = __atomic_load_n(&stats->spurious, __ATOMIC_ACQUIRE);
    out->last_m_irq = __atomic_load_n(&stats->last_m_irq, __ATOMIC_ACQUIRE);
    out->last_s_irq = __atomic_load_n(&stats->last_s_irq, __ATOMIC_ACQUIRE);
    out->rearm_blocked = __atomic_load_n(&stats->rearm_blocked, __ATOMIC_ACQUIRE);
    out->ibs_wake = __atomic_load_n(&stats->ibs_wake, __ATOMIC_ACQUIRE);
    out->ibs_sleep = __atomic_load_n(&stats->ibs_sleep, __ATOMIC_ACQUIRE);
    out->ibs_ack = __atomic_load_n(&stats->ibs_ack, __ATOMIC_ACQUIRE);
    out->ibs_ack_rx = __atomic_load_n(&stats->ibs_ack_rx, __ATOMIC_ACQUIRE);
    out->ibs_wake_tx = __atomic_load_n(&stats->ibs_wake_tx, __ATOMIC_ACQUIRE);
    /* The length is read with acquire first: it is what publishes the bytes below. */
    const UINT32 sampled = __atomic_load_n(&stats->rx_sample_len, __ATOMIC_ACQUIRE);
    const UINT32 copied = (sampled > DAGU_BT_IRQ_RX_SAMPLE_BYTES) ? DAGU_BT_IRQ_RX_SAMPLE_BYTES
                                                                 : sampled;
    for (UINT32 i = 0u; i < copied; i++) {
        out->rx_sample[i] = stats->rx_sample[i];
    }
    for (UINT32 i = copied; i < DAGU_BT_IRQ_RX_SAMPLE_BYTES; i++) {
        out->rx_sample[i] = 0u;
    }
    out->rx_sample_len = copied;
}

/* The single predicate behind `ok=1`: the line fired, it carried frames in both directions, and
 * nothing had to be taken out of the FIFO by hand. `bt.irqtest` ANDs this with the two HCI
 * answers (version and BD_ADDR), so a line that fires on an empty FIFO cannot pass. */
static inline BOOL daguBtIrqTestPassed(const DaguBtIrqSnapshot &snapshot)
{
    return snapshot.irq_count > 0u && snapshot.poll_fallback == 0u && snapshot.rx_frames > 0u &&
           snapshot.tx_frames > 0u;
}

/* ---------------------------------------------------------------------------------------------
 * 7. `bt.irqtest [slow]`.
 *
 * Manual by construction, like `bt.phaseb`: the boot call site never starts it. `slow` keeps the
 * link at 115200 (the documented stop-loss when the 3.2 Mbit/s switch does not take on this
 * boot), the bare verb uses whatever rate the last Phase A/B left.
 * ------------------------------------------------------------------------------------------- */
enum DaguBtIrqtestArg : UINT32 {
    DAGU_BT_IRQTEST_ARG_RUN = 0,  /* `bt.irqtest`      -- the link's current rate */
    DAGU_BT_IRQTEST_ARG_SLOW = 1, /* `bt.irqtest slow` -- 115200, for a switch that did not take */
};

static inline UINT32 daguBtIrqtestArg(const CHAR8 *rest)
{
    if (rest == nullptr) {
        return DAGU_BT_IRQTEST_ARG_RUN;
    }
    UINTN at = 0u;
    while (rest[at] == ' ' || rest[at] == '\t') {
        at++;
    }
    const CHAR8 *token = rest + at;
    UINTN length = 0u;
    while (token[length] != '\0' && token[length] != ' ' && token[length] != '\t' &&
           token[length] != '\r' && token[length] != '\n') {
        length++;
    }
    /* Exact word, the same discipline as daguBtProbeArg(): "slo" is not "slow". */
    if (length == 4u && token[0] == 's' && token[1] == 'l' && token[2] == 'o' && token[3] == 'w') {
        return DAGU_BT_IRQTEST_ARG_SLOW;
    }
    return DAGU_BT_IRQTEST_ARG_RUN;
}

enum DaguBtIrqtestOutcome : UINT32 {
    DAGU_BT_IRQTEST_IDLE = 0,           /* never asked for on this boot */
    DAGU_BT_IRQTEST_OK = 1,             /* both answers came in over the SPI 607 line */
    DAGU_BT_IRQTEST_NO_WINDOW = 2,      /* SE6 is not mapped: nothing to attach to */
    DAGU_BT_IRQTEST_NO_LINK = 3,        /* Phase A (or the firmware it needs) never got an answer */
    DAGU_BT_IRQTEST_IRQ_UNAVAILABLE = 4,/* armcpu_spi_attach(639) refused: no fallback, by design */
    DAGU_BT_IRQTEST_TX_FAIL = 5,        /* the command never left the TX FIFO */
    DAGU_BT_IRQTEST_RX_TIMEOUT = 6,     /* the line fired, but no complete frame arrived in time */
    DAGU_BT_IRQTEST_BAD_EVENT = 7,      /* frames arrived, but not the Command Complete asked for */
    DAGU_BT_IRQTEST_STATUS_NONZERO = 8, /* the controller answered, and refused */
    DAGU_BT_IRQTEST_NO_IRQ = 9,         /* frames were produced with zero GIC entries: impossible */
    DAGU_BT_IRQTEST_POLLED = 10,        /* bytes had to be taken outside the ISR: poll_fallback != 0 */
};

static inline const CHAR8 *daguBtIrqtestOutcomeName(UINT32 outcome)
{
    switch (outcome) {
    case DAGU_BT_IRQTEST_IDLE: return "idle";
    case DAGU_BT_IRQTEST_OK: return "ok";
    case DAGU_BT_IRQTEST_NO_WINDOW: return "no-window";
    case DAGU_BT_IRQTEST_NO_LINK: return "no-link";
    case DAGU_BT_IRQTEST_IRQ_UNAVAILABLE: return "irq-unavailable";
    case DAGU_BT_IRQTEST_TX_FAIL: return "tx-fail";
    case DAGU_BT_IRQTEST_RX_TIMEOUT: return "rx-timeout";
    case DAGU_BT_IRQTEST_BAD_EVENT: return "bad-event";
    case DAGU_BT_IRQTEST_STATUS_NONZERO: return "status-nonzero";
    case DAGU_BT_IRQTEST_NO_IRQ: return "no-irq";
    case DAGU_BT_IRQTEST_POLLED: return "polled";
    default: return "unknown";
    }
}

/* ---------------------------------------------------------------------------------------------
 * 8. The kernel half (implemented in DaguBtIrqTransport.cpp).
 *
 * These declarations are here, not in a second header, because they are spelled entirely with
 * `types.h` types: no IOReturn, no event_t, no IOKit. Keeping them in the pure header is what
 * lets DaguBtProbe.cpp call the engine without including any kernel header itself, and it keeps
 * the new surface to exactly two files (this header + one TU).
 *
 * Lifetime, per `_work/modules/bluetooth/phase-c-design.md` §5.1 (order not interchangeable):
 * attach -> [reset -> arm_rx -> send/wait_frame ...] -> detach. `armcpu` has no detach call, so
 * the ISR stays registered for the life of the platform; `gActive` is what makes a later entry a
 * no-op instead of a dereference of a gone window.
 * ------------------------------------------------------------------------------------------- */
#define DAGU_BT_IRQ_DEFAULT_TIMEOUT_MS 500u
#define DAGU_BT_IRQ_WAIT_SLICE_US      2000u
/* How long the *polled* path's one-shot WAKE_IND waits for the controller's 0xFC before the frame is
 * written anyway (DaguBtProbe.cpp uartWakeIfAsleep). 20 ms is the reference port's settle
 * (J716fWcnProbe.cpp:1183-1190 sends 0xFD, waits 20 ms, then retries the command), and it is short
 * enough that a controller which ignores the handshake costs one frame's latency rather than the
 * command's whole budget. The interrupt engine below does not use it: it retries with the geometry
 * in the next block. */
#define DAGU_BT_IBS_WAKE_WAIT_MS       20u

/* The wake handshake is retried, not attempted once (v81 wrote HCI_Reset into a controller whose
 * last word had been 0xFE and then waited 21 s for an answer that could not come). Geometry, and
 * the reason each number is what it is:
 *
 *   - round 0 is a *fast poll*: DAGU_BT_IBS_WAKE_FAST_STEPS x DAGU_BT_IBS_WAKE_FAST_STEP_US =
 *     50 x 100 us = 5 ms. A QCA6390 answers 0xFC within well under a millisecond when it is awake
 *     enough to answer at all, so the common case costs microseconds and nothing else; the
 *     reference port fast-polls the same way for the same reason (J716fWcnProbe.cpp:2402-2405).
 *   - rounds 1..DAGU_BT_IBS_WAKE_ROUNDS-1 re-send 0xFD and poll coarsely, because a controller
 *     that did not answer a burst did not hear it, not because it is busy.
 *   - DAGU_BT_IBS_WAKE_TOTAL_MS caps the worst case at 95 ms -- hci_qca.c retransmits at 100 ms, so
 *     this is the same order of magnitude, and the 500 ms the previous geometry allowed is what
 *     made *every* frame of a v82 scan take a third of a second.
 *
 * When no 0xFC ever arrives the engine does not keep paying: the caller treats the controller as
 * awake and writes the frame (see wakeAsleepControllerLocked() in DaguBtIrqTransport.cpp). Keeping
 * gIbsAsleep set would make every following frame block for the whole budget again.
 *
 * The engine starts every session in the ASLEEP state on purpose: the first H4 command after the
 * hand-off always performs a clean 0xFD -> 0xFC wake, which is the one case where the controller's
 * ROM/NVM sleep policy is unknown (the reference puts it the same way at
 * J716fWcnProbe.cpp:2207-2209: "Start the runtime worker in IBS ASLEEP state so the first H4
 * command from bluetoothd always performs a clean 0xFD -> 0xFC wake handshake"). */
#define DAGU_BT_IBS_WAKE_ROUNDS        3u
#define DAGU_BT_IBS_WAKE_FAST_STEPS    50u
#define DAGU_BT_IBS_WAKE_FAST_STEP_US  100u
#define DAGU_BT_IBS_WAKE_ROUND_MS      45u
#define DAGU_BT_IBS_WAKE_STEP_US       5000u
/* 45000 us / 5000 us = 9 polls per retry round; derived so a change to either number cannot
 * silently turn one round into 250 ms or into a single poll. */
#define DAGU_BT_IBS_WAKE_STEPS         (DAGU_BT_IBS_WAKE_ROUND_MS * 1000u / DAGU_BT_IBS_WAKE_STEP_US)
/* The whole handshake's worst case, in ms: one fast round + (ROUNDS - 1) coarse ones. 95 ms with
 * the numbers above -- the budget `bt.*` latency is judged against, and small enough that a dead
 * IBS handshake cannot be mistaken for a slow link. */
#define DAGU_BT_IBS_WAKE_TOTAL_MS                                              \
    (DAGU_BT_IBS_WAKE_FAST_STEPS * DAGU_BT_IBS_WAKE_FAST_STEP_US / 1000u +     \
     (DAGU_BT_IBS_WAKE_ROUNDS - 1u) * DAGU_BT_IBS_WAKE_ROUND_MS)
/* The RX watermark the interrupt path programs, from the level at which the SE tells the controller
 * to stop (RX_RFR_WATERMARK_REG, i.e. DaguBtCore.h daguBtRxRfrWatermark(depth)).
 *
 * The watermark has to be *strictly below* the RFR de-assert level. The SE stops the flow at that
 * level, so a watermark at or above it is a source the hardware can never raise: the only interrupt
 * left is RX_FIFO_LAST, which is the stale-timeout tail flush -- one FIFO entry per lull, never a
 * burst. That is exactly the v70 signature (`last_s` bit 27 in every sample, bit 26 never once, one
 * entry per interrupt). Half the RFR level, clamped to [1, DAGU_BT_IRQ_RX_WATERMARK_IRQ]. */
static inline UINT32 daguBtIrqRxWatermark(UINT32 rfrLevel)
{
    UINT32 level = rfrLevel / 2u;
    if (level == 0u) {
        level = 1u;
    }
    if (level > DAGU_BT_IRQ_RX_WATERMARK_IRQ) {
        level = DAGU_BT_IRQ_RX_WATERMARK_IRQ;
    }
    return level;
}

/* What the probe hands the engine: the mapped SE6 window, the rate the link is at (for the log
 * line only) and the probe's own TX path -- the engine must not own a second FIFO writer, because
 * the one in DaguBtProbe.cpp is the one Phase A/B proved on hardware. */
struct DaguBtIrqPort {
    volatile UINT32 *se6; /* SE6's kIOMapInhibitCache mapping; null = refuse to attach */
    UINT32 baud;          /* informational: 115200 or 3200000 */
    BOOL (*send)(const UINT8 *frame, UINT32 length); /* probe's FIFO + START_TX */
};

/* armcpu_spi_attach()'s output, kept for the console line: the readback word and the router
 * value armcpu reports are the two facts that say the GIC accepted the line at all. */
struct DaguBtIrqAttachInfo {
    UINT32 status; /* IOReturn as an unsigned word (0 = kIOReturnSuccess) */
    UINT32 readback;
    UINT32 routerLo;
    UINT32 routerHi;
    UINT32 rxWatermark; /* RX_WATERMARK_REG as the engine programmed it (daguBtIrqRxWatermark) */
};

/* Register INTID 639 (SPI 607, level) and open the three GENI sources. False means "no interrupt",
 * and there is no silent fallback: `bt.irqtest` reports `irq-unavailable` and stops. */
BOOL dagu_bt_irq_attach(const DaguBtIrqPort &port, DaguBtIrqAttachInfo *info);
VOID dagu_bt_irq_detach(VOID); /* restore the polling path's enables and mask the line */
BOOL dagu_bt_irq_attached(VOID);

/* Clear counters, parser and ring. Called before every attach so `bt.status` never mixes two
 * sessions' numbers. */
VOID dagu_bt_irq_reset(VOID);

/* Start / stop the secondary (RX) sequencer. arm_rx is what the ISR re-arms after RX_FIFO_LAST;
 * stop_rx disables that re-arm first so the probe's cancel/abort cannot race the ISR. */
BOOL dagu_bt_irq_arm_rx(VOID);
VOID dagu_bt_irq_stop_rx(VOID);

/* Hand one H4 frame to the probe's TX path; the counters are the engine's.
 *
 * QCA IBS: a pending WAKE_IND is acknowledged first, and if the controller's last word was
 * SLEEP_IND (0xFE) the engine sends 0xFD and gives it up to DAGU_BT_IBS_WAKE_WAIT_MS for the 0xFC
 * before writing the frame. Without those two steps a sleeping controller never reads the command
 * at all. */
BOOL dagu_bt_irq_send(const UINT8 *frame, UINT32 length);

/* Answer a WAKE_IND the handler could not answer itself. The ISR runs in primary interrupt context,
 * where the probe's TX path (busy-wait plus LOG_*) must not run, so it only latches "0xFC owed" and
 * wakes the waiting thread; this call writes the byte from thread context. Every pass of
 * dagu_bt_irq_wait_frame() and every dagu_bt_irq_send() calls it, so a pending ack is answered
 * within one wait slice even if no further WAKE_IND arrives. Returns true when it wrote one 0xFC. */
BOOL dagu_bt_irq_service_ibs(VOID);

/* Block (in slice-sized thread_block()s woken by the ISR) until one complete H4 frame is queued or
 * the budget expires. Returns false with *got == 0 on timeout. */
BOOL dagu_bt_irq_wait_frame(UINT32 timeoutMs, UINT8 *out, UINT32 capacity, UINT32 *got);

VOID dagu_bt_irq_snapshot(DaguBtIrqSnapshot *out);

#endif /* DAGU_BT_TRANSPORT_CORE_H */
