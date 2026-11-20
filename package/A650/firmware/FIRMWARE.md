# A650 GMU / CP firmware

**These binaries are committed to git as a deliberate exception to AGENTS.md §2.7.**
The user authorised it on 2026-11-21 so that the A650 module is self-contained: the code,
the register tables and the firmware it needs all live under `package/A650`, and a lost
`.cache` cannot leave the GPU line unbuildable. Total size 100 KiB.

Everything else proprietary (IPSW, Data seed, kernelcache, trust cache) still follows the
normal rule and stays in `.cache/firmware` untracked.

## Files

| File | Bytes | sha256 | Role |
|---|---|---|---|
| `a650_gmu.bin` | 41548 | `df79fa8482fcc7587bb239b9c9e2b24bce4729893b990fe3f82b30da8175b01c` | GMU firmware, loaded by `A650GmuLoadAndStartHfi` |
| `a650_sqe.fw` | 31632 | `b4c27420fd6a5c6b511b254cc0fad8cdd40eea38ceb3418f895a1084f4460487` | CP / SQE microcode |
| `a650_zap.elf` | 13964 | `8c914261b415a183cb0a22bb3892d1b2100aec101515a4e114b16a294afa4112` | ZAP image, device-signed build |
| `a650_zap.mdt` | 6860 | `cd18c39625d9e92f21ac15c84f2bab8ce884c5b00fb73ae7379ccc159c5a3650` | ZAP table of contents |
| `a650_zap.b00` | 148 | `ec9b9d5a67456384809624b14a00d15d36297e5f2e75728504cd872bc95e0947` | ZAP segment |
| `a650_zap.b01` | 6712 | `89462c9166556eeb1e58596e2d36570dfbc7f68687dce88778f8d486603a4c2d` | ZAP segment |
| `a650_zap.b02` | 1676 | `a415e5452fa8f597670a6e51010e97bfabca7d20fbce8044caed64d9d5873113` | ZAP segment |

## Provenance

- `a650_gmu.bin` and `a650_sqe.fw` come from the Debian package
  `firmware-qcom-soc` 20261019-1 (`/lib/firmware/qcom/a650_*`), which is the public
  reference build for this GPU family.
- The ZAP set is the **device-signed** image taken from this tablet's
  `/vendor/firmware_mnt/image/a650_zap.*`. It must stay board-specific: a
  reference-signed ZAP will not authenticate against this device.
- Extraction notes and the original pins were recorded in
  `UniXNU-dagu/proprietary-files.txt`. **Two of those pins did not match the files on
  disk when this manifest was written**, which is why the table above is now the
  authority:
  - `a650_sqe.fw`: the manifest listed `c863ceac…`, the file is `b4c27420…`
  - the ZAP was listed as a single `a650_zap.mbn`; the board actually ships
    `a650_zap.mdt` plus `.b00/.b01/.b02` segments and a device-signed `.elf`

## How it is consumed

`scripts/build-dagu-a650-gmu.py` reads `a650_gmu.bin` from this directory, verifies its
sha256 against the pin in that script, and emits the blob the kernel embeds. Nothing here
is parsed at runtime by the kernel itself.

## Refreshing a file

Anything replaced here must also update the sha256 in this table **and** in the consumer:
`build-dagu-a650-gmu.py` for `a650_gmu.bin`; `proprietary-files.txt` for the record of
where it came from. Update both in the same commit, otherwise the next person cannot tell
which copy is authoritative.
