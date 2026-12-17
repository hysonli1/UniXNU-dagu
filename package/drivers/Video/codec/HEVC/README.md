# HEVC Codec Layer (`package/drivers/Video/codec/HEVC`)

Holds HEVC-specific video decode/encode components for SM8250-AC IRIS2 (Venus):

- `hvcC` / VPS-SPS-PPS adaptation (shared Annex-B conversion lives in `../AnnexBConverter.{h,cpp}`)
- SM8250-AC IRIS2 HEVC internal buffer calculators (`SCRATCH` / `SCRATCH_1` / `PERSIST_1`)
- 8-bit NV12 Linear (`420v`/`420f`) and 10-bit P010 Linear (`x420`) decode support (M3/M4.5)
- Offline HEVC decode self-test stream
