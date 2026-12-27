# apple-msr

Clean-room C library and CLI unlocking Apple Silicon's fixed-function **Media Scaler / Rotator (`MSR`)**, **Adaptive Scaling Engine (`MSR_ASE_CORE`)**, **Histogram Collection Unit (`HCU v2`)**, and **15×9 Signed Separable Conv2D** coprocessor — at **0% GPU** and **< 0.65 W**.

Compiles on stock macOS with zero private SDK headers (resolves `IOSurfaceAccelerator.framework` and unprivileged `libIOReport.dylib` via `dlopen`/`dlsym` at runtime).

---

## Live Benchmarks (Base Apple M3 · `Mac15,12`)

| Hardware Engine | Workload | Throughput | Notes |
|---|---|---|---|
| **Polyphase Sinc Scaler** | 1080p → 4K BGRA | **307.9 FPS** (3.25 ms) | Standard scaler; 40/4 LSB Gibbs ringing on step edges · 0.462 W MSR |
| **`MSR_ASE_CORE` Directional** | 1080p → 4K BGRA | **263.3 FPS** (3.80 ms) | **Exact `0/0 LSB` ringing** · 0.651 W MSR (+41.0% rail jump proves silicon wake) |
| **`MSR_ASE_CORE` Enhancer** | 4K 1:1 NV12 (`420v`) | **69.5 FPS** (14.40 ms) | YCbCr-only (`0xe00002c2` on BGRA); requires `DirectionalScalingEnable` to wake ASE · 0.512 W MSR |
| **`HCU v2` Hardware Histogram** | 1080p BGRA (3×128 bins) | **491.5 FPS** (2.03 ms) | Exact `2,073,600` pixel sum per channel via `HistogramBinMode = 1` |
| **MSR 15×9 Signed Conv2D** | 1080p FP16 (`RGhA`) | **606.5 FPS** (1.65 ms) | Q4.12 signed fixed-point separable FIR, unclamped negative & >1.0 FP16 tensors (`max_err=0.00000`) |
| **Hardware Symmetric Transform** | 90°/180°/270° & H/V Flip | All 7 modes | Zero-GPU hardware rotation & mirroring |

---

## Build & Verify

```bash
make
make test
make bench
```

## CLI Usage

```bash
# Inspect live silicon capabilities from AppleM2ScalerCSCDriver
./build/apple-msr info

# Run full FPS + ringing + unprivileged IOReport wattage suite
./build/apple-msr bench

# Zero-ringing 2x hardware upscale via MSR_ASE_CORE (0% GPU)
./build/apple-msr upscale input.png output_ase.png --scale 2.0 --ase

# Compare against standard polyphase sinc
./build/apple-msr upscale input.png output_std.png --scale 2.0 --std

# Hardware MSR_ASE_CORE enhancement (0%-GPU BGRA -> NV12 -> ASE Enhance -> BGRA)
./build/apple-msr enhance input.png enhanced.png

# Hardware signed 15x9 separable Conv2D (sharpen, blur, blur15, box, sobelx)
./build/apple-msr conv2d input.png convolved.png --kernel blur15

# Hardware HCU v2 3x128-bin RGB histogram (<2 ms at 1080p)
./build/apple-msr hist input.png

# Hardware rotation / flip
./build/apple-msr rotate input.png rotated.png --op 90
```

## C Library Quickstart (`include/apple_msr.h`)

```c
#include "apple_msr.h"

msr_ctx_t *msr = msr_open();
IOSurfaceRef src = msr_surface_create_bgra(1920, 1080);
IOSurfaceRef dst = msr_surface_create_bgra(3840, 2160);

// Wake MSR_ASE_CORE for zero-ringing 1080p -> 4K upscaling
msr_upscale_ase(msr, src, dst);

// Run arbitrary signed 15x9 separable 2D convolution on FP16 tensors
float h[5] = { -0.5f, 0.25f, 1.0f, 0.75f, -0.125f };
float v[3] = { -0.25f, 1.0f, 0.5f };
msr_conv2d_separable(msr, fp16_src, fp16_dst, h, 5, v, 3);

// Read 3x128-bin hardware histogram from HCU v2
msr_histogram_t hist;
msr_histogram(msr, src, NULL, NULL, &hist);

msr_close(msr);
```

---

## Hardware Notes

- **PMGR Domain**: `MSR_ASE_CORE` is present on base M3 (`Mac15,12`), M3 Pro, and M3 Max.
- **`EnhanceEnable` quirk**: Passing `EnhanceEnable` alone on NV12 returns `kIOReturnSuccess` while silently bypassing the enhancer (~285 FPS, 0% modified pixels). Pairing `EnhanceEnable` with `DirectionalScalingEnable` wakes `MSR_ASE_CORE` and engages the hardware enhancement pipe (~69 FPS at 4K).
- **Custom Conv2D orientation**: `AppleM2ScalerCSCDriver` executes 2D separable cross-correlation in Q4.12 fixed-point (`4096 = 1.0`, 15 horizontal × 9 vertical taps, 32 phases). `msr_conv2d_separable` automatically reverses the tap order to compute standard mathematical 2D convolution.
- **Private SPI Disclaimer**: This project uses undocumented macOS private framework symbols (`IOSurfaceAccelerator.framework`, `libIOReport.dylib`) for research and local acceleration. Do not use in Mac App Store submissions; Apple may change private SPIs in future macOS releases.

## License

MIT
