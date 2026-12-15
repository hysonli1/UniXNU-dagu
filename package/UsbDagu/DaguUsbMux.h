// SPDX-License-Identifier: BSD-2-Clause-Patent
/* DaguUsbMux.h -- pure logic core for the dagu usbmux (Apple device-side) channel.
 *
 * This unit is the device half of the wire protocol that macOS `usbmuxd` speaks to a
 * real iPad over the vendor interface (0xFF/0xFE/0x02, bulk OUT 0x03, bulk IN 0x83).
 * It is deliberately free of IOKit, USB, socket and logging code: every function below
 * is a pure codec or a pure state machine, so package/UsbDagu/tests/usbmux_test.cpp can
 * compile it on the host and pin it byte for byte against the real capture.
 *
 * Frame layout, as captured on the wire (all integers big-endian, 16-bit sequences):
 *
 *   +--------+--------+------------------ ... ------------------+
 *   | proto  | length | payload (length - headerLen bytes)        |
 *   +--------+--------+-------------------------------------------+
 *      u32      u32
 *
 * Protocol version 1 uses an 8-byte header (proto, length only).  Version 2 and later
 * use a 16-byte header that inserts the magic and the two 16-bit sequence numbers:
 *
 *   proto u32 | length u32 | magic u32 = 0xFACEFACE (we build) / 0xFEEDFACE (host sent)
 *   | tx_seq u16 | rx_seq u16
 *
 * The version-negotiation frame itself is always 8-byte-header framed (it is sent before
 * a version is agreed): proto 0, length 20, then version u32, features u32, reserved u32.
 *
 * Because a v1 frame and a v2 frame share their first eight bytes, the decoder decides
 * from the magic once at least 16 bytes (and a declared length of at least 16) are
 * present.  A truncated v2 header therefore reports NeedMore first and is classified
 * correctly when the rest arrives; the stream reassembler relies on exactly that.
 *
 * The TCP segments carried in proto 6 frames are real TCP (32-bit sequence and acknowledgment
 * numbers as RFC 793 defines them, 16-bit window, 16-bit checksum).  The device is always the
 * passive side: the host sends the SYN, we connect(127.0.0.1:<dport>) so the local
 * lockdownd/usbmuxd accepts us as a client and then answer SYN-ACK.  The answer is deliberately
 * allowed to wait for that connect (DaguMuxConnecting): at boot the host's SYN arrives before
 * this board's lockdownd is listening, and a RST then costs the link for good.  This unit only
 * *describes* that work (DaguMuxAction); it never performs it.
 *
 * Simplifications that are intentional (they are enough for a 4-connection device link,
 * not a general TCP stack):
 *   - no retransmission queue: duplicate or out-of-order segments are dropped and the
 *     current ACK is re-sent; the host retransmits on its own timer;
 *   - every segment that carries payload is acknowledged (ack = seq + payloadLen) in
 *     ESTABLISHED, from the moment the host ACKs our SYN-ACK, whether or not the local
 *     socket is connected yet: an unacknowledged segment is a host retransmission storm;
 *   - when local data is already available it rides on the ACK (plain ACK, no PSH -- what
 *     Apple's device-side mux sends), otherwise the answer is a pure ACK;
 *   - no window scaling or options: doff must be 5 (Apple's SYN is doff 5);
 *   - receive window is a fixed 0x0200 bytes, the value the host itself advertises;
 *   - the checksum is filled with zero in built segments (the host does not validate it,
 *     measured), but dagu_tcp_checksum()/dagu_tcp_checksum_pseudo() implement the real
 *     one's-complement sum for the day the host starts checking.
 *
 * Naming/type rules: D-019 only (package/Common/types.h), no globals, no constructors.
 */
#ifndef DAGU_USB_MUX_H
#define DAGU_USB_MUX_H

#include "types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------- frame geometry / protocol constants ---------------- */
#define DAGU_MUX_V1_HDR_LEN 8u
#define DAGU_MUX_V2_HDR_LEN 16u
#define DAGU_MUX_VERSION_FRAME_LEN 20u
/* Frame magic. Apple's own device-side mux (AppleUSBDeviceMux) writes 0xFACEFACE in every v2 frame
 * it builds; the frames captured from macOS usbmuxd use 0xFEEDFACE, and neither side validates the
 * field on receive. So DAGU_MUX_MAGIC_TX is what we write and DAGU_MUX_MAGIC is what we accept (the
 * parser takes either, which keeps the existing captures valid). */
#define DAGU_MUX_MAGIC 0xFEEDFACEu    /* host -> device: accepted on receive */
#define DAGU_MUX_MAGIC_TX 0xFACEFACEu /* device -> host: what every built frame carries */
#define DAGU_MUX_VERSION_FEATURES 8u

/* Largest frame the decoders accept.  It is also the stream buffer size, so a single
 * frame always fits after the previous ones have been drained. */
#define DAGU_MUX_MAX_FRAME 65536u
#define DAGU_MUX_STREAM_CAP 65536u

/* Frame protos actually seen on the wire. */
#define DAGU_MUX_PROTO_VERSION 0u /* version negotiation, 20-byte frame */
#define DAGU_MUX_PROTO_PLIST 2u   /* plist/lockdown style message */
#define DAGU_MUX_PROTO_TCP 6u     /* raw TCP segment */

#define DAGU_MUX_MAX_SESSIONS 4u
#define DAGU_MUX_LOCAL_LOCKDOWN_PORT 62078u
#define DAGU_MUX_TCP_WINDOW 0x0200u
#define DAGU_MUX_INITIAL_SEQ 0u

/* ---------------- TCP header constants ---------------- */
#define DAGU_TCP_HDR_LEN 20u
#define DAGU_TCP_CSUM_OFF 16u

#define DAGU_TCP_FIN 0x01u
#define DAGU_TCP_SYN 0x02u
#define DAGU_TCP_RST 0x04u
#define DAGU_TCP_PSH 0x08u
#define DAGU_TCP_ACK 0x10u
#define DAGU_TCP_URG 0x20u
#define DAGU_TCP_FLAG_MASK 0x3Fu

/* ---------------- status ----------------
 * One vocabulary for every function here.  Codes are stable: the kernel-side glue
 * switches on them and the host tests compare them by name. */
typedef enum {
    DaguMuxOk = 0,
    DaguMuxNeedMore = 1,   /* header/segment incomplete, call again with more bytes */
    DaguMuxBadHeader = 2,  /* malformed field that more bytes cannot repair */
    DaguMuxBadLength = 3,  /* length/doff inconsistent with the bytes supplied */
    DaguMuxBadProto = 4,   /* proto is not 0/2/6 */
    DaguMuxNoSpace = 5,    /* caller buffer (or frame array) too small */
    DaguMuxOverflow = 6    /* stream buffer cannot hold the chunk; chunk rejected */
} DaguMuxStatus;

/* ---------------- big-endian helpers (the only place shifts live) ---------------- */
static inline UINT16 daguBe16(const UINT8 *p)
{
    return (UINT16)(((UINT16)p[0] << 8) | (UINT16)p[1]);
}

static inline UINT32 daguBe24(const UINT8 *p)
{
    return ((UINT32)p[0] << 16) | ((UINT32)p[1] << 8) | (UINT32)p[2];
}

static inline UINT32 daguBe32(const UINT8 *p)
{
    return ((UINT32)p[0] << 24) | ((UINT32)p[1] << 16) | ((UINT32)p[2] << 8) | (UINT32)p[3];
}

static inline VOID daguBe16Put(UINT8 *p, UINT16 v)
{
    p[0] = (UINT8)((v >> 8) & 0xFFu);
    p[1] = (UINT8)(v & 0xFFu);
}

static inline VOID daguBe24Put(UINT8 *p, UINT32 v)
{
    p[0] = (UINT8)((v >> 16) & 0xFFu);
    p[1] = (UINT8)((v >> 8) & 0xFFu);
    p[2] = (UINT8)(v & 0xFFu);
}

static inline VOID daguBe32Put(UINT8 *p, UINT32 v)
{
    p[0] = (UINT8)((v >> 24) & 0xFFu);
    p[1] = (UINT8)((v >> 16) & 0xFFu);
    p[2] = (UINT8)((v >> 8) & 0xFFu);
    p[3] = (UINT8)(v & 0xFFu);
}

/* ---------------- frames ---------------- */
typedef struct {
    UINT8 proto;     /* 0/2/6, from the first word */
    UINT8 version;   /* header layout: 1 = 8-byte, 2 = 16-byte */
    UINT8 headerLen; /* DAGU_MUX_V1_HDR_LEN or DAGU_MUX_V2_HDR_LEN */
    UINT16 txSeq;    /* v2 only, 0 for v1 */
    UINT16 rxSeq;    /* v2 only, 0 for v1 */
    UINT32 length;   /* whole frame including the header */
    UINT32 magic;    /* v2 only, DAGU_MUX_MAGIC; 0 for v1 */
} DaguMuxHeader;

typedef struct {
    DaguMuxHeader header;
    const UINT8 *payload; /* points into the caller's/stream's buffer; NULL when empty */
    UINTN payloadLen;     /* length - headerLen */
} DaguMuxFrame;

/* Parse a frame header out of buf.  Returns
 *   DaguMuxOk        header complete and the declared frame is fully present;
 *   DaguMuxNeedMore  fewer than 8 bytes, or fewer than `length` bytes;
 *   DaguMuxBadProto  proto not 0/2/6;
 *   DaguMuxBadLength declared length outside [headerLen, DAGU_MUX_MAX_FRAME].
 * A frame with trailing bytes (the next frame in the same buffer) is DaguMuxOk; only
 * the first `length` bytes belong to it. */
DaguMuxStatus dagu_mux_parse_header(const UINT8 *buf, UINTN len, DaguMuxHeader *out);

/* Build a frame header.  version 1 emits the 8-byte form; version 2 emits the 16-byte
 * magic+seq form.  Proto 0 is always emitted with the 8-byte form regardless of
 * `version`, because the version frame precedes negotiation.  *outLen receives 8 or 16.
 * Returns DaguMuxNoSpace when cap is too small, DaguMuxBadProto for an unknown proto,
 * DaguMuxBadHeader for a version other than 1/2, DaguMuxBadLength for length < header. */
DaguMuxStatus dagu_mux_build_header(UINT8 *out, UINTN cap, UINT8 version, UINT8 proto,
                                    UINT32 length, UINT16 txSeq, UINT16 rxSeq, UINTN *outLen);

/* ---------------- version negotiation ---------------- */
typedef struct {
    UINT8 proto;      /* always 0 */
    UINT32 length;    /* always 20 */
    UINT32 version;   /* 2 in the captured macOS frame */
    UINT32 features;  /* 8 in the captured macOS frame */
    UINT32 reserved;  /* 0 */
} DaguMuxVersion;

/* Write the canonical 20-byte version frame: 0, 20, version, 8, 0.  This reproduces the
 * exact frame the host sends (and that we echo as our answer). */
VOID dagu_mux_build_version(UINT32 version, UINT8 out[DAGU_MUX_VERSION_FRAME_LEN]);

/* Parse the 20-byte version frame.  DaguMuxNeedMore below 20 bytes, DaguMuxBadHeader
 * when proto/length are not 0/20. */
DaguMuxStatus dagu_mux_parse_version(const UINT8 *buf, UINTN len, DaguMuxVersion *out);

/* ---------------- TCP segments ---------------- */
typedef struct {
    UINT16 sport;
    UINT16 dport;
    UINT32 seq;    /* 32-bit sequence number (RFC 793); the wire field is 4 big-endian bytes */
    UINT32 ack;    /* 32-bit acknowledgment number, same encoding */
    UINT8 dataOff; /* header length in 32-bit words; must be 5 */
    UINT8 flags;   /* DAGU_TCP_* bits */
    UINT16 window;
    UINT16 checksum;
    UINT16 urgent;
    const UINT8 *payload; /* buf + 20 */
    UINTN payloadLen;
} DaguTcpSegment;

/* Parse one 20-byte-header TCP segment.  `len` is the whole segment (header+payload),
 * i.e. the mux frame length minus the mux header length.  DaguMuxNeedMore below 20
 * bytes, DaguMuxBadHeader when doff < 5, DaguMuxBadLength when doff > 5 (we never
 * negotiate options, so 20 + payload == len is required) or when a SYN carries data. */
DaguMuxStatus dagu_tcp_parse(const UINT8 *buf, UINTN len, DaguTcpSegment *out);

/* Build one segment (doff 5, checksum 0).  Returns the number of bytes written, or 0
 * when cap is too small, the flags carry bits outside DAGU_TCP_FLAG_MASK, the payload
 * pointer is missing, or a SYN is given a payload (SYN must be empty). */
UINTN dagu_tcp_build(UINT8 *out, UINTN cap, UINT16 sport, UINT16 dport, UINT32 seq, UINT32 ack,
                     UINT8 flags, UINT16 window, const UINT8 *payload, UINTN payloadLen);

/* Real TCP checksum (one's complement of the folded 16-bit sum).  The checksum field
 * itself reads as zero.  Kept complete even though built frames fill it with zero. */
UINT16 dagu_tcp_checksum(const UINT8 *seg, UINTN len);

/* Same, with the IPv4 pseudo-header words folded in (protocol 6 is implied).  For a
 * segment whose checksum field already holds the result, the sum over pseudo+segment
 * folds to 0xFFFF (the usual verification rule). */
UINT16 dagu_tcp_checksum_pseudo(UINT32 saddr, UINT32 daddr, const UINT8 *seg, UINTN len);

/* ---------------- device-side TCP state machine ---------------- */
typedef enum {
    DaguMuxClosed = 0,
    DaguMuxSynRcvd = 1,
    DaguMuxEstablished = 2,
    DaguMuxFinWait = 3, /* we sent FIN first (local socket closed) */
    DaguMuxLastAck = 4, /* host sent FIN; we answered FIN|ACK and await its final ACK */
    DaguMuxReset = 5,
    DaguMuxConnecting = 6 /* SYN admitted, local connect(2) being retried, no answer yet */
} DaguMuxState;


/* What the kernel glue must do to the local socket after a step.  Exactly one action is
 * reported per input; DaguMuxActNone means "nothing new". */
typedef enum {
    DaguMuxActNone = 0,
    DaguMuxActConnect = 1, /* sock_connect(127.0.0.1, action.port) */
    DaguMuxActSend = 2,    /* write(action.data, action.len) to the local socket */
    DaguMuxActClose = 3    /* close the local socket (peer FIN/RST, connect failure) */
} DaguMuxActKind;

typedef struct {
    DaguMuxActKind kind;
    UINT16 port;         /* Connect */
    const UINT8 *data;   /* Send: points at the frame's payload, valid until the buffer is reused */
    UINTN len;           /* Send */
} DaguMuxAction;

typedef struct {
    UINT8 flags;
    UINT32 seq;
    UINT32 ack;
    const UINT8 *payload;
    UINTN payloadLen;
} DaguMuxOutSegment;

typedef struct {
    DaguMuxState nextState;
    DaguMuxAction local;
    UINT8 outCount; /* 0..2 segments to put on the wire, in order */
    DaguMuxOutSegment out[2];
} DaguMuxStep;

typedef struct {
    DaguMuxState state;
    UINT16 hostPort;    /* host's ephemeral sport; our session key */
    UINT16 localPort;   /* dport the host asked for (62078 = lockdownd) */
    UINT32 ourIsn;      /* our initial sequence number (0); TCP sequence numbers are 32 bits */
    UINT32 ourSeq;      /* next byte we send */
    UINT32 hostIsn;     /* host's initial sequence number */
    UINT32 hostSeq;     /* next host byte we expect */
    BOOL localReady;    /* local connect(2) completed */
    BOOL hostAcked;     /* host ACKed our SYN-ACK before the connect completed */
} DaguMuxSession;

/* Zero a step before use; every entry point also does this itself. */
VOID dagu_mux_step_clear(DaguMuxStep *out);

/* Feed one parsed TCP segment into the machine, updating *s and describing the answer.
 * Intentional simplifications are documented at the top of this file. */
VOID dagu_mux_tcp_input(DaguMuxSession *s, const DaguTcpSegment *seg, DaguMuxStep *out);

/* Admit a fresh SYN without answering it.  Records the segment, enters DaguMuxConnecting and
 * reports the CONNECT action, leaving outCount at 0: the SYN-ACK is produced later by
 * dagu_mux_tcp_local_ready() once that connect succeeds.  Returns true when the segment was
 * admitted (a SYN without ACK into CLOSED); false leaves *s and *out untouched otherwise, so a
 * caller can fall back to dagu_mux_tcp_input() for every other segment.
 *
 * This exists for the start-up race: the host's usbmuxd sends its SYN as soon as the vendor
 * interface appears, which is before this board's lockdownd listens on 127.0.0.1:62078.  Answering
 * with RST then costs the link for good (the host does not retry a refused connection), so the
 * caller retries connect(2) on a timer instead and releases the answer here when it succeeds.
 * While CONNECTING a retransmitted SYN only updates the sequence to acknowledge -- the newest one
 * wins -- and never starts a second connect or produces a segment.  The retry budget belongs to
 * the caller (this unit has no clock) and ends with dagu_mux_tcp_local_failed(). */
BOOL dagu_mux_tcp_connect_defer(DaguMuxSession *s, const DaguTcpSegment *seg, DaguMuxStep *out);

/* Local connect succeeded: records that the socket can carry bytes now.  In CONNECTING this is
 * what releases the deferred answer: SYN-ACK (ack = the newest host sequence seen) and the move
 * to SYN_RCVD.  In SYN_RCVD the wire side is already ESTABLISHED by the host's ACK (see
 * dagu_mux_tcp_input), so this only records readiness and normally returns false. */
BOOL dagu_mux_tcp_local_ready(DaguMuxSession *s, DaguMuxStep *out);

/* Local connect failed, or a CONNECTING wait ran out of retries: answer RST|ACK and go to
 * RESET.  Returns true when a segment was produced. */
BOOL dagu_mux_tcp_local_failed(DaguMuxSession *s, DaguMuxStep *out);

/* Data read from the local socket: emits one ACK|PSH segment and advances our seq.
 * Only allowed in ESTABLISHED (returns false otherwise). */
BOOL dagu_mux_tcp_local_data(DaguMuxSession *s, const UINT8 *data, UINTN len,
                             DaguMuxStep *out);

/* Local socket closed without a host FIN: emits FIN|ACK and enters FIN_WAIT.  Only
 * allowed in ESTABLISHED (returns false otherwise). */
BOOL dagu_mux_tcp_local_close(DaguMuxSession *s, DaguMuxStep *out);

/* ---------------- session table (fixed array, no malloc) ---------------- */
typedef struct {
    DaguMuxSession sessions[DAGU_MUX_MAX_SESSIONS];
    UINT8 used[DAGU_MUX_MAX_SESSIONS];
} DaguMuxSessionTable;

VOID dagu_mux_table_init(DaguMuxSessionTable *t);

/* Allocate a CLOSED session for hostPort/localPort.  Returns NULL when all four slots
 * are taken. */
DaguMuxSession *dagu_mux_session_alloc(DaguMuxSessionTable *t, UINT16 hostPort,
                                       UINT16 localPort);

/* Return a slot to the table (tolerates NULL / already-free pointers). */
VOID dagu_mux_session_free(DaguMuxSessionTable *t, DaguMuxSession *s);

/* Look up by the host's ephemeral port (the local port is 62078 for every session and
 * therefore cannot be the key).  Returns NULL when absent. */
DaguMuxSession *dagu_mux_session_find_by_port(DaguMuxSessionTable *t, UINT16 hostPort);

/* ---------------- USB bulk stream reassembly ---------------- */
typedef struct {
    UINT8 buf[DAGU_MUX_STREAM_CAP];
    UINTN used;      /* valid bytes at the front of buf */
    UINT32 frames;   /* total complete frames emitted */
    UINT32 errors;   /* malformed streams dropped */
    UINT32 overflows;/* chunks rejected because they did not fit */
} DaguMuxStream;

VOID dagu_mux_stream_init(DaguMuxStream *s);

/* Append `len` bytes and emit every complete frame into out[0..*outCount).  The frame
 * payload pointers point into s->buf and stay valid until the next push.
 *
 * Returns DaguMuxOverflow when the chunk does not fit in the free space (the buffer is
 * left untouched and the chunk must be dropped), DaguMuxBadHeader/BadLength when the
 * buffered bytes are malformed (the whole pending buffer is then discarded, because a
 * length-based stream cannot be resynchronised reliably), DaguMuxNoSpace when more
 * frames are ready than outCap can hold (nothing is consumed; call again with a bigger
 * array), or DaguMuxOk. */
DaguMuxStatus dagu_mux_stream_push(DaguMuxStream *s, const UINT8 *data, UINTN len,
                                   DaguMuxFrame *out, UINTN outCap, UINTN *outCount);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* DAGU_USB_MUX_H */
