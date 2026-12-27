#ifndef APPLE_MSR_H
#define APPLE_MSR_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <IOSurface/IOSurface.h>

#ifdef __cplusplus
extern "C" {
#endif

// Opaque handle to Apple Silicon's Media Scaler / Rotator (MSR / MSR_ASE_CORE)
typedef struct msr_ctx msr_ctx_t;

// Opaque handle to unprivileged IOReport energy telemetry
typedef struct msr_power msr_power_t;

// Hardware capabilities queried directly from AppleM2ScalerCSCDriver
typedef struct {
    int ase_api_version;          // Adaptive Scaling Engine API version (2 on M3)
    int hcu_api_version;          // Histogram Collection Unit API version (2 on M3)
    int hdr_api_version;          // HDR pipeline API version (2 on M3)
    int h_taps;                   // Max horizontal FIR taps (15 on M3)
    int v_taps;                   // Max vertical FIR taps (9 on M3)
    int h_phases;                 // Horizontal polyphase count (32 on M3)
    int v_phases;                 // Vertical polyphase count (32 on M3)
    int coeff_pre_bits;           // Signed fixed-point integer bits (4 -> Q4.12)
    int coeff_post_bits;          // Signed fixed-point fractional bits (12 -> 4096 = 1.0)
    int histogram_bins;           // Bins per channel (128 on M3)
    int max_src_width;
    int max_src_height;
    int max_h_upscale;
    int max_v_upscale;
    bool has_directional_scaling; // MSR_ASE_CORE anti-ringing upscaler
    bool has_enhancement;         // MSR_ASE_CORE YCbCr detail enhancer
    bool has_histogram;           // HCU 3x128-bin hardware histogram
    bool has_hdr;
    bool has_film_grain;
    bool has_fp16;                // Signed 64-bit half-float RGBA ('RGhA')
    bool has_compression;         // Interchange lossless compression
    bool has_rotation;            // Symmetric 90/180/270 rotate & flip
} msr_caps_t;

typedef enum {
    MSR_FILTER_POLYPHASE = 0,       // Standard polyphase sinc scaler
    MSR_FILTER_ASE_DIRECTIONAL = 1, // Wakes MSR_ASE_CORE (zero-ringing directional upscale)
    MSR_FILTER_NEAREST = 2,         // Nearest-neighbor
} msr_filter_t;

// Hardware symmetric transforms (bitfield accepted by kIOSurfaceAcceleratorSymmetricTransformKey)
typedef enum {
    MSR_TRANSFORM_NONE       = 0,
    MSR_TRANSFORM_FLIP_H     = 1,
    MSR_TRANSFORM_FLIP_V     = 2,
    MSR_TRANSFORM_ROTATE_180 = 3,
    MSR_TRANSFORM_TRANSPOSE  = 4,
    MSR_TRANSFORM_ROTATE_90  = 5,
    MSR_TRANSFORM_ROTATE_270 = 6,
    MSR_TRANSFORM_TRANSVERSE = 7,
} msr_transform_t;

typedef struct {
    msr_filter_t filter;
    msr_transform_t transform;
    bool enhance;          // Requires YCbCr/NV12 + MSR_FILTER_ASE_DIRECTIONAL to engage ASE
    bool noise_estimation;
    bool hdr;
    bool lock_in_scaler;   // Force frame through scaler pipe even on 1:1 size match
    bool force_max_speed;  // Request peak MSR clock
} msr_transform_opts_t;

typedef struct {
    uint32_t x;
    uint32_t y;
    uint32_t width;
    uint32_t height;
} msr_rect_t;

typedef struct {
    uint32_t num_bins;         // Typically 128
    uint32_t bins[3][128];     // 3 channels x 128 bins
    uint64_t channel_sums[3];  // Sum of bin counts per channel
} msr_histogram_t;

typedef struct {
    double elapsed_s;
    double msr_watts;
    double gpu_watts;
    double ane_watts;
    double dram_watts;
} msr_power_sample_t;

// --- Lifecycle & Capabilities ---
msr_ctx_t *msr_open(void);
void msr_close(msr_ctx_t *ctx);
const msr_caps_t *msr_get_caps(const msr_ctx_t *ctx);

// --- IOSurface Helpers ---
IOSurfaceRef msr_surface_create_bgra(int width, int height);
IOSurfaceRef msr_surface_create_nv12(int width, int height, bool full_range);
IOSurfaceRef msr_surface_create_fp16(int width, int height);

// --- Core Hardware Operations (0% GPU) ---

// General transform / upscale / CSC / rotate / enhance
int msr_transform(msr_ctx_t *ctx,
                  IOSurfaceRef src,
                  IOSurfaceRef dst,
                  const msr_transform_opts_t *opts);

// Convenience: 1080p->4K (or arbitrary) MSR_ASE_CORE zero-ringing upscale
int msr_upscale_ase(msr_ctx_t *ctx, IOSurfaceRef src, IOSurfaceRef dst);

// Convenience: Standard polyphase sinc upscale (for A/B comparison)
int msr_upscale_polyphase(msr_ctx_t *ctx, IOSurfaceRef src, IOSurfaceRef dst);

// Convenience: Hardware enhancer on NV12 (wakes MSR_ASE_CORE)
int msr_enhance_nv12(msr_ctx_t *ctx, IOSurfaceRef src_nv12, IOSurfaceRef dst_nv12);

// Convenience: End-to-end 0%-GPU hardware enhance on BGRA (BGRA -> NV12 -> ASE Enhance -> BGRA)
int msr_enhance_bgra(msr_ctx_t *ctx, IOSurfaceRef src_bgra, IOSurfaceRef dst_bgra);

// Hardware signed separable 2D convolution (up to 15 horizontal x 9 vertical taps on M3).
// Computes mathematical 2D convolution: out[y,x] = sum_{dy,dx} in[y-dy, x-dx] * v[dy] * h[dx]
// Works on 8-bit BGRA/NV12 (clamped to [0,255]) AND full signed FP16 ('RGhA', unclamped!).
int msr_conv2d_separable(msr_ctx_t *ctx,
                         IOSurfaceRef src,
                         IOSurfaceRef dst,
                         const float *h_kernel,
                         int h_len,
                         const float *v_kernel,
                         int v_len);

// Hardware 3x128-bin histogram via HCU v2 (IosaColorManagerMSR10).
// If dst_opt is NULL, a matching scratch surface is allocated/reused internally.
// If roi_opt is NULL, the full source surface is histogrammed.
int msr_histogram(msr_ctx_t *ctx,
                  IOSurfaceRef src,
                  IOSurfaceRef dst_opt,
                  const msr_rect_t *roi_opt,
                  msr_histogram_t *out);

// --- Unprivileged Live Power Measurement (IOReport) ---
msr_power_t *msr_power_open(void);
void msr_power_close(msr_power_t *pwr);
int msr_power_begin(msr_power_t *pwr);
int msr_power_end(msr_power_t *pwr, msr_power_sample_t *out);

#ifdef __cplusplus
}
#endif

#endif // APPLE_MSR_H
