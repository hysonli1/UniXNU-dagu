# QR log export over OneSend

The firmware log can be scanned off the panel as a rotating QR code, which matters
because after userdata is flashed there is no Android left and therefore no adb to pull
a file with. This note records what the OneSend protocol actually accepts, what the
firmware sends, and the traps that cost several cycles.

## Sender side

`package/UniXNUPkg/Driver/AdvancedLogDxe` builds the frames and calls
`QrEncodeData` from `MsGraphicsPkg/Library/QrEncoderLib`. Enable the menu with
`tools = true` in `board.toml` `[payload]`.

A frame is 28 header bytes, the block, then a CRC32 of everything before it:

| Offset | Field |
| --- | --- |
| 0 | `O`, `S` magic |
| 2 | protocol version, 2 |
| 3 | **profile id** (see below) |
| 4 | session id |
| 8 | sequence |
| 12 | block count |
| 16 | block length, u16 |
| 18 | reserved |
| 20 | total payload length |
| 24 | payload CRC32 |

## What OneSend accepts

From `lib/core/optical_transfer.dart`, the receiver looks up a pair, not just a length:

~~~dart
static TransferMode? fromProfile(int id, int blockLength) {
  return switch ((id, blockLength)) {
    (0, 720)  => reliable,
    (1, 1320) => fast,
    (2, 1700) => fast,
    (3, 2921) => turbo,
    _ => null,
  };
}
~~~

| Profile | Block | Mode | Encoder | Frame interval |
| --- | --- | --- | --- | --- |
| 0 | 720 | reliable | systematic frames | 125 ms |
| 2 | 1700 | fast | LT fountain | 41.7 ms |
| 3 | 2921 | turbo | LT fountain | 41.7 ms |

**Any other block length is rejected outright.** 1000 and 2400 were tried and both
produced "not a OneSend code" on the phone. Only the four pairs above are legal.

## Why fast and turbo still work without a fountain encoder

fast and turbo switch the sender to a rateless LT code, but that only matters when the
payload spans more than one block. With a single block:

~~~dart
// LTEncoder.encode, indices.length == 1
output.setRange(0, end - start, _payload, start);   // plain copy, no XOR
~~~

and `_solitonCdf(1)` samples index 0 every time. So a payload that fits in one block is
byte-identical to what our systematic sender produces. The firmware therefore picks:

~~~c
mBlockLength = (PayloadLen <= ONESEND_BLOCK_TURBO) ? ONESEND_BLOCK_TURBO : ONESEND_BLOCK_RELIABLE;
~~~

and sets byte 3 to 3, 2 or 0 to match. A payload larger than 2921 bytes falls back to
reliable, which is systematic by design, so no fountain code is ever needed.

The trade is symbol density. The frame is always padded to `blockLength`, so a 1.4 KiB
log still encodes as a full 2953-byte turbo frame:

| Mode | Bytes per frame | QR version | Modules |
| --- | --- | --- | --- |
| reliable | 752 | 21 | 101 |
| fast | 1732 | 35 | 157 |
| turbo | 2953 | 40 | 177 |

## Symbol size on the panel

`RegionSize = MIN(Content->Width, Content->Height)` then minus one eighth for the quiet
zone. A QR is square, so the smaller side decides. The tools page used to start at
`Ui->ContentTop`, which sits below the logo and the version lines, and that capped the
symbol near 670 px on a 1600x2560 panel.

The tools page now owns the whole screen while it runs:

~~~c
Content.Y      = 0;
Content.Height = Ui->FooterTop;     // stop above the status lines
RegionSize     = MIN(1600, 1722) - 1/8   // about 1400 px
~~~

That is roughly 8 pixels per module for turbo and 14 for reliable, which scans
comfortably.

## Frame cadence

OneSend reliable runs 720 bytes at 125 ms per frame. The speed gears were previously
5000/2000/1000/500/250 ms, so the fastest setting was still twice as slow as the
protocol and the default was eight times slower. They are now 1000/500/250/180/125 ms,
defaulting to 250 ms. Down and Up change the gear while the code is on screen.

## Traps

1. **Block length alone is not enough.** The profile id in header byte 3 must match, or
   the receiver reads `(0, 1700)` and reports "not a OneSend code".
2. **Only four block lengths exist.** Inventing 1000 or 2400 cannot work.
3. **fast and turbo are only free for a single block.** More than one block means a real
   LT fountain encoder with a bit-exact robust-soliton distribution.
4. **The QR is square, so give it height.** Starting the content rect below the logo
   wastes most of a tall panel.
5. **The symbol carries the padded block, not the payload.** A short log still costs a
   version 40 symbol in turbo mode.

## Current settings

| Setting | Value |
| --- | --- |
| Preferred mode | turbo (profile 3, 2921 bytes) |
| Fallback | reliable (profile 0, 720 bytes) |
| Content rect | full width, top of screen to the footer |
| Region cap | 1800 px |
| Speed gears | 1000/500/250/180/125 ms, default 250 |
