# package/drivers/Video/firmware — Venus (IRIS2) firmware staging

This directory holds **no** binaries in git. It is the staging point for the
Venus firmware image the driver has to hand to the secure monitor through
`qcom_scm_pas_*` (PAS id **9**, see `dts/dagu.dts` → `qcom,venus@aab0000`).

## What has to be here

| File | Role | Source on device |
|---|---|---|
| `venus.mdt` | header of the split image (offset/size table) | `/vendor/firmware/venus.mdt` on the stock Android slot |
| `venus.b00`…`venus.b0N` | segments referenced by `venus.mdt` | same directory |
| `venus.mbn` | single-file / relocatable variant (some SKUs ship this instead) | same directory |

The loader accepts either shape. `venus.mdt` + segments is what the stock
`qcom,pil-tz-generic` node consumes on this SKU, so that is the primary target;
`venus.mbn` is accepted as a fallback because relocatable PAS images are
authenticated through `PAS_MEM_SETUP` rather than a fixed load address.

## Extraction (host side, device must be the 22081281AC / dagu unit)

Pull the firmware out of the tablet's own `vendor` filesystem / `vendor_boot`
ramdisk. Do **not** take Venus blobs from another SM8250 device: PAS images are
signed per model and `PAS_AUTH_AND_RESET` fails closed on a mismatch, which
presents as a silent `-EINVAL` from SCM with no Venus register progress.

Drop the extracted files here, then confirm they are ignored:

```
git -C <repo> status --short package/drivers/Video/firmware   # must print nothing
git -C <repo> check-ignore -v package/drivers/Video/firmware/venus.mdt
```

and register them in `proprietary-files.txt` so the build knows they are
required inputs rather than accidental leftovers.

## Build-time embedding

Mirror the Adreno650 pattern: the build wraps the blobs into a `__DATA,__const`
blob and the driver references

```c
extern const unsigned char dagu_venus_firmware[];
extern const unsigned long  dagu_venus_firmware_bytes;
```

so the kernel image is self-contained and the firmware does not have to be
mounted from a filesystem at boot. See `package/Adreno650/kernel/zap/A650Zap.cpp`
for the working example (PAS 13 / `dagu_a650_zap_firmware`).

## Red lines

- Never commit a blob, never paste a blob into a log, never bundle a blob from
  a different model.
- Never write a Venus image into `pil_video_region@0x86e00000` from user space;
  the secure monitor owns that region once `PAS_INIT_IMAGE` succeeds.
