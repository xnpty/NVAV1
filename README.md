# NVAV1

**Native macOS AV1 hardware video decoding** for NVIDIA RTX GPUs (**Ampere / Ada Lovelace / Blackwell**), running alongside [lzhoang2801/NVDriver](https://github.com/lzhoang2801/NVDriver) via a standalone companion kernel extension (`NVAV1.kext`) — **zero userspace dylib injection, zero `DYLD_INSERT_LIBRARIES`, and sealed APFS SSV intact**.

> **Upstream integration:** This exact AV1 decoder + `AppleAVD` bridge is also submitted directly to `NVDriver` in [lzhoang2801/NVDriver#42](https://github.com/lzhoang2801/NVDriver/pull/42). Use `NVAV1.kext` if you want native AV1 hardware decode on **any stock `NVDriver` build** (KPI v12+) without rebuilding `NVGeForce.kext`.

## Why Native `AppleAVD` Instead of Userspace Dylib Injection?

| | Userspace dylib shim (e.g. `libnvencvt.dylib`) | **NVAV1 (`NVAV1.kext`)** |
|---|---|---|
| **VideoToolbox registration** | Hooks Metal plugin + private VT SPI per process | Native kernel `AppleAVD` `IOService` (`IOAVDAV1DecodeCapabilities`) picked up directly by macOS `AppleVideoDecoder.bundle` |
| **Apps & Browsers** | Works in Metal apps when injected | Works natively in **Safari, Chrome, Edge, QuickTime, IINA, Final Cut Pro** (`VTIsHardwareDecodeSupported('av01') == 1`) |
| **CLI tools (`ffmpeg`, `avconvert`)** | Requires `DYLD_INSERT_LIBRARIES` wrapper (`nvenc-run`) | Works natively out of the box from frame 0 |
| **Surface detiling** | CPU SIMD / userspace staging | **GPU Copy Engine DMA** directly from NVDEC VRAM DPB to `IOSurface` |
| **System integrity** | Modifies/injects into userspace plugins | Standard AuxKC kext linking only to `com.lzhoang2801.NVRMOpen` public KPI; **APFS SSV stays sealed** |

## GPU Compatibility

| GPU Generation | Architecture / NVDEC | Status | Notes |
|---|---|---|---|
| **RTX 40 series** (4050–4090 Desktop & Laptop) | Ada Lovelace (`0xC9B0`, gen 5) | **Verified bit-exact** | Tested on RTX 4050 Laptop (`10DE:28E1`), macOS Tahoe `26.7.1` (`25G241`) |
| **RTX 30 series** (3050–3090 Desktop & Laptop) | Ampere (`0xC7B0`, gen 5) | **Supported in code** | Identical NVDEC AV1 method offsets & `nvdec_av1_pic_s` layout; awaiting community hardware verification |
| **RTX 50 series** (5060–5090) | Blackwell (`0xCFB0`, gen 6) | **Enabled in code** | Wired with Blackwell Copy Engine `blackwellGobKind` & extended GPFIFO base; awaiting RTX 50 hardware verification |
| **RTX 20 / GTX 16 series** | Turing (`0xC4B0`, gen 4) | **Hardware N/A** | Turing NVDEC lacks AV1 silicon; `NVAV1.kext` detects this and cleanly declines to load (macOS falls back to CPU AV1) |

## Features

- **Bit-exact NVDEC `0xC7B0`/`0xC9B0+` AV1 Main Profile decoder:**
  - 8-bit (`420v`/`420f`) and 10-bit (`x420`/`xf20`) 4:2:0, up to 8K (`8192×8192`)
  - Multi-tile frames, B-frame / `show_existing_frame` reordering, Film Grain synthesis
  - Adaptive Quantization (`aq-mode=1/2/3`) with hardware unsigned-magnitude + `segment_quant_sign` encoding
  - Global Motion (`setupShearParams`), MFMV temporal motion field projection, Superres scaling, delta-Q / delta-LF, CDEF, Loop Restoration
- **Zero dependency on `NVGeForce.kext`:**
  - Links exclusively to `com.lzhoang2801.NVRMOpen` public KPI (`v12` and `v13+` ABI-compatible)
  - Owns isolated per-session GMMU VA space, NVDEC + Copy Engine GPFIFO channels, VT-d/DMAR-safe `IODMACommand` `IOSurface` pinning, interrupt-driven completion wakeup, and IOKit power-tree S3 sleep/wake handling

## Verification Results (RTX 4050 Laptop, macOS 26.7.1)

- **Bit-exact conformance (33 / 33 PASS, `maxD=0/0` vs `aomdec`):**
  - Core suite: `128×128` through `1920×1080` (8-bit & 10-bit, B-frames, multi-tile, film grain, Global Motion) — `PSNR=999.99`, `maxD=0/0`
  - Adaptive Quantization (`feat_aq1`, `feat_aq2`, `aq1_nodq`, `aq1_lowq`, `aq1_q63`, `aq1_cq56..62`, SYNC & ASYNC) — all `maxD=0/0`
  - Single-session long-stream stress (>27 ring-buffer wraps): `432/432` GOP32 (SYNC & ASYNC), `432/432` AQ3, `270/270` AQ1, `128/128` 1440p, `80/80` 4K — `errs=0`, `bad=0`, `maxD=0/0`
- **Live applications:** Sustained YouTube **1080p / 1440p / 4K `av01`** playback in Safari & Chrome/Edge without VP9 fallback, with zero `NVDEC AV1` / `AppleVideoDecoder` warnings or buffer-pool errors.

## Repository Layout

| Path | Description |
|---|---|
| `kext/include/NVAV1/` | Standalone AV1 types, decoder/parser structs, NVDEC pushbuffer helper, `NVRMOpen` GPU runtime & `IOSurface` ABI |
| `kext/include/vendor/` | Vendored public headers: `NVRMOpenKPI.h` and NVIDIA MIT open-gpu-doc (`clc5b0.h`, `clc7b0.h`, `clc9b0.h`, `nvdec_drv.h`, `nvtypes.h`) |
| `kext/src/NVAV1Gpu.cpp` | Standalone `NVRMOpen` GMMU VA space, GPFIFO channels, Copy Engine VRAM zero & block-linear detile, interrupt semaphore wait |
| `kext/src/NVAV1Parser.cpp` | AV1 OBU parser, DPB/CDF/MFMV/Global Motion/Superres/Film Grain planner |
| `kext/src/NVAV1Decoder.cpp` | NVDEC `0xC7B0`/`0xC9B0+` picture setup & pushbuffer encoder |
| `kext/src/NVAV1Entropy.cpp` | AV1 default CDF tables |
| `kext/src/NVAV1AppleAVD.cpp` | Native `AppleAVD` `IOService` + `AppleAVDUserClient` VideoToolbox bridge |
| `tools/` | `vt_av1_verify.cpp` (bit-exact VideoToolbox suite) & `vt_stress.cpp` (multi-loop SYNC/ASYNC stress test) |
| `scripts/` | `build.sh`, `install.sh`, `uninstall.sh`, `make_fixtures.sh` |
| `docs/architecture.md` | Technical notes on the `AppleAVD` user-client ABI and NVDEC AV1 hardware contract |

## Building & Installing

### Prerequisites
- macOS x86_64 with Xcode Command Line Tools and [NVDriver](https://github.com/lzhoang2801/NVDriver) (`NVRMOpen.kext` installed)
- [Acidanthera MacKernelSDK](https://github.com/acidanthera/MacKernelSDK) cloned into `vendor/MacKernelSDK` (or passed via `MACKERNELSDK=/path/to/MacKernelSDK`)

### Build
```bash
git clone https://github.com/acidanthera/MacKernelSDK vendor/MacKernelSDK
bash scripts/build.sh
```
Outputs:
- `build/NVAV1.kext` (ad-hoc signed, verified zero weak/`___chkstk` symbols)
- `build/tools/vt_av1_verify` and `build/tools/vt_stress`

### Install
> **Note:** If your `NVGeForce.kext` already includes PR #42 (built-in AV1 support), `install.sh` will automatically detect it and refuse to install a duplicate `AppleAVD` class.

```bash
sudo bash scripts/install.sh
sudo reboot
```

### Verify After Reboot
```bash
# Optional: generate local AV1 test vectors (requires: brew install ffmpeg aom)
bash scripts/make_fixtures.sh ./fixtures

# Run bit-exact VideoToolbox HW AV1 verification
./build/tools/vt_av1_verify ./fixtures

# Run 432-frame single-session async stress test
./build/tools/vt_stress ./fixtures/feat_aq1.ivf ./fixtures/ref_feat_aq1.yuv 24 1 aq1_432f
```

### Uninstall
```bash
sudo bash scripts/uninstall.sh
sudo reboot
```

## Credits & License

- **Author:** Anh Tài (`xnpty`)
- Built for [lzhoang2801/NVDriver](https://github.com/lzhoang2801/NVDriver) using its public `NVRMOpen` kernel KPI.
- Hardware register & structure references from NVIDIA `open-gpu-doc` / `open-gpu-kernel-modules` (MIT) and the AV1 specification.
- Licensed under the **MIT License** (see [LICENSE](LICENSE)). Vendored headers retain their upstream licenses.
