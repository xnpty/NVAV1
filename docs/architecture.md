# NVAV1 Architecture & Hardware Contract Notes

This document summarizes the key engineering findings behind native macOS AV1 hardware decoding on NVIDIA NVDEC (`0xC7B0` / `0xC9B0+`) via `AppleAVD`.

## 1. Standalone Kext Design (`NVRMOpen` KPI v12+)

`NVAV1.kext` matches `IOProviderClass = NVRMOpen` (`IOMatchCategory = AppleAVD`) and registers `AppleAVD` + `AppleAVDUserClient` directly without modifying `NVGeForce.kext`:

- **KPI ABI compatibility:** Queries `nvrm_kpi_get_version() >= 12` and passes a 512-byte padded buffer to `nvrm_kpi_get_gpu_info()` so both `NVRMOpen` KPI v12 (`NVDriver` `master`) and v13+ work with the same binary. Only uses `nvrm_kpi_channel_kick_doorbell()` (present in all v12+ builds).
- **Interrupt wakeup without conflict:** Uses `nvrm_kpi_register_event_cb()` (multi-slot on `NVRMOpenAdapter`) to wake waiting threads on `NVRM_EVENT_MASK_FIFO_COMPLETE` via `assert_wait_deadline` + `thread_wakeup` with an atomic epoch counter.
- **S3 sleep/wake without conflict:** Does **not** call `nvrm_kpi_register_pm_hooks()` (which is single-slot and owned by `NVGeForce.kext`). Instead, `AppleAVD` joins the IOKit power tree (`PMinit` / `joinPMtree` / `registerPowerDriver`) and bumps `resetGen` on sleep so sessions cleanly reopen after wake.
- **VT-d / DMAR safety:** Locates the parent `IOPCIDevice` via `provider->getProvider()` and pins VideoToolbox destination `IOSurface` pages through `IODMACommand::withSpecification(..., IOMapper::copyMapperForDevice(pciDevice))` before importing them with `nvrm_kpi_import_phys_memory_owned()`.

## 2. `AppleVideoDecoder.bundle` (`Fghrn`) User-Client ABI

macOS `VTDecoderXPCService` loads `AppleVideoDecoder.bundle`, discovers `AppleAVD` via `IOAVDAV1DecodeCapabilities`, and talks to `AppleAVDUserClient` via 6 selectors:

- **`selector == 8` (async):** Registers the 64-bit Mach async completion callback (`AVDFrameReceiver::FrameEvent`, expects 6 `io_user_reference_t` args: `{0, frameId, decodeErr, frameId & 0xF, 0, 0}`).
- **`selector == 0` (session init):**
  - Returns session handle (`outBuf[0] = 1`), rating (`outBuf[16] = 400`), and **disjoint** user-mapped shared memory regions backed by a 384 KiB zeroed buffer:
    - `+0x08`: `0` (optional Apple metadata pointer, null-checked)
    - `+0x10`: `sva + 0x00000` (128 KiB — holds the 16 × `0xe58`-byte frame ring buffer)
    - `+0x18`: `sva + 0x20000` (64 KiB)
    - `+0x20`: `sva + 0x30000` (64 KiB)
    - `+0x28`: `sva + 0x40000` (64 KiB — per-frame state written every frame; **must never alias `+0x10`**, otherwise every 16th frame corrupts `ring[0]`'s release list and drains `BufferPoolId[1]`)
    - `+0x30`: `0` (`uint32_t` flag, **not** a pointer)
    - `+0x38`: `sva + 0x50000` (64 KiB)
  - Rejects dimensions `< 66px` with `kIOReturnUnsupported` to respect NVDEC's lossy DBLK/CDEF minimum dimension constraint.
- **`selector == 1` (session close):** Tears down the active `NVAv1AvdSession`.
- **`selector == 3` / `selector == 4` (map / unmap):** Maps/unmaps bitstream and scratch buffers with slot-keyed IOVAs (`0x10000000 + (slot + 1) * 0x01000000`) to prevent IOVA collisions across long streams (>256 mappings), and prioritizes `unmapId` matching on unmap.
- **`selector == 2` (decode frame):**
  - Reads bitstream user VA (`+0x010`), bitstream length (`+0x160`), `frameId` (`+0x12c`), `cmdStatus` (`+0x130`), and exact destination `IOSurfaceID` (`+0x128` / `+0x154` / `+0x150`).
  - When `cmdStatus == 0x33` (`show_existing_frame`), `AppleVideoDecoder` has already emitted the reference surface from its own `ref_frame_map[]`; `NVAV1` advances its AV1 DPB tracker (`commitShowExisting`) without re-invoking NVDEC or touching any `IOSurface`.

## 3. Proven NVDEC `0xC7B0`/`0xC9B0` AV1 Hardware Contract Details

1. **Segmentation Alternative QP (`SEG_LVL_ALT_Q`):**
   - `NVC9B0` reads `segment_feature_data[i][0]` as an **8-bit unsigned magnitude (`0..255`)** combined with **`segment_quant_sign` bit `i`** (`1` = negative).
   - Passing a raw two's-complement negative `short` (e.g. `-6 = 0xFFFA`) causes HW to read `0xFA = 250`, clamping `baseQ - 250` to `0` (lossless) and triggering entropy desync (`error_status = 0x5`).
2. **MFMV Temporal Motion Field Projection:**
   - Matches `libaom` `_av1_setup_motion_field`: `refStamp` starts at `1`, `mf*_type` is 1-based (`LAST=1..ALTREF=7`), and `mfmv_offset` / `mfmv_side` track signed relative order-hint distances.
3. **Global Motion Shear Parameters:**
   - `setupShearParams` computes the affine/rotzoom shear factors (`alpha`, `beta`, `gamma`, `delta`) packed as 4× `int16_t` at `globalModel[i][6..7]`.
4. **Superres Initial Subpel Offset:**
   - `RS_SCALE_EXTRA_BITS = 14 - 6 = 8`, requiring `+(1LL << 7)` rounding in `superres_init_{luma,chroma}_subpel_x`.
5. **Copy Engine Detiling:**
   - NVDEC outputs 16Bx2 block-linear (`tileformat = 1`, `gob_height = 0` → `yLog2 = 1`).
   - Copy Engine detiles Luma and Chroma directly into the pinned `IOSurface` (`blackwellGobKind = (elemBytes == 1 ? 1 : elemBytes == 2 ? 2 : 0)` for Blackwell `0xCAB5+`), followed by L2 dirty flush + membar before releasing the host completion semaphore.
