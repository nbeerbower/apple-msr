#include "apple_msr.h"

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <math.h>
#include <CoreFoundation/CoreFoundation.h>

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond, fmt, ...) do { \
    if (cond) { \
        printf("  [PASS] " fmt "\n", ##__VA_ARGS__); \
        g_pass++; \
    } else { \
        printf("  [FAIL] " fmt "\n", ##__VA_ARGS__); \
        g_fail++; \
    } \
} while (0)

static uint16_t f2h(float f) { _Float16 h = (_Float16)f; uint16_t u; memcpy(&u, &h, 2); return u; }
static float h2f(uint16_t u) { _Float16 h; memcpy(&h, &u, 2); return (float)h; }

static void test_ase_zero_ringing(msr_ctx_t *ctx) {
    printf("\nTest 1: MSR_ASE_CORE Anti-Ringing Directional Upscaling (1080p -> 4K)\n");
    IOSurfaceRef src = msr_surface_create_bgra(1920, 1080);
    IOSurfaceRef dst_std = msr_surface_create_bgra(3840, 2160);
    IOSurfaceRef dst_ase = msr_surface_create_bgra(3840, 2160);

    IOSurfaceLock(src, 0, NULL);
    int bpr = (int)IOSurfaceGetBytesPerRow(src);
    uint8_t *base = (uint8_t *)IOSurfaceGetBaseAddress(src);
    for (int y = 0; y < 1080; y++) {
        uint8_t *row = base + y * bpr;
        for (int x = 0; x < 1920; x++) {
            uint8_t v = (x < 960) ? 40 : 215;
            row[x*4+0] = row[x*4+1] = row[x*4+2] = v; row[x*4+3] = 255;
        }
    }
    IOSurfaceUnlock(src, 0, NULL);

    CHECK(msr_upscale_polyphase(ctx, src, dst_std) == 0, "Standard polyphase upscale succeeded");
    CHECK(msr_upscale_ase(ctx, src, dst_ase) == 0, "MSR_ASE_CORE directional upscale succeeded");

    int std_ring = 0, ase_ring = 0;
    IOSurfaceLock(dst_std, kIOSurfaceLockReadOnly, NULL);
    IOSurfaceLock(dst_ase, kIOSurfaceLockReadOnly, NULL);
    int dbpr = (int)IOSurfaceGetBytesPerRow(dst_std);
    const uint8_t *b1 = (const uint8_t *)IOSurfaceGetBaseAddress(dst_std);
    const uint8_t *b2 = (const uint8_t *)IOSurfaceGetBaseAddress(dst_ase);
    for (int y = 64; y < 2160 - 64; y += 8) {
        for (int x = 64; x < 3840 - 64; x++) {
            uint8_t v1 = b1[y * dbpr + x * 4 + 1];
            uint8_t v2 = b2[y * dbpr + x * 4 + 1];
            if (v1 < 40 && (40 - v1) > std_ring) std_ring = 40 - v1;
            if (v1 > 215 && (v1 - 215) > std_ring) std_ring = v1 - 215;
            if (v2 < 40 && (40 - v2) > ase_ring) ase_ring = 40 - v2;
            if (v2 > 215 && (v2 - 215) > ase_ring) ase_ring = v2 - 215;
        }
    }
    IOSurfaceUnlock(dst_std, kIOSurfaceLockReadOnly, NULL);
    IOSurfaceUnlock(dst_ase, kIOSurfaceLockReadOnly, NULL);

    CHECK(std_ring >= 10, "Polyphase sinc exhibits expected Gibbs ringing (%d LSB)", std_ring);
    CHECK(ase_ring == 0, "MSR_ASE_CORE eradicates ringing to exact 0 LSB (measured=%d)", ase_ring);

    CFRelease(src); CFRelease(dst_std); CFRelease(dst_ase);
}

static void test_enhance_nv12(msr_ctx_t *ctx) {
    printf("\nTest 2: MSR_ASE_CORE Hardware Enhancer (BGRA rejected, NV12 active)\n");
    IOSurfaceRef bgra_s = msr_surface_create_bgra(640, 480);
    IOSurfaceRef bgra_d = msr_surface_create_bgra(640, 480);
    msr_transform_opts_t opt = { .filter = MSR_FILTER_ASE_DIRECTIONAL, .enhance = true };
    int r_bgra = msr_transform(ctx, bgra_s, bgra_d, &opt);
    CHECK(r_bgra == (int)0xe00002c2, "EnhanceEnable rejects BGRA with 0xe00002c2 (got 0x%08x)", r_bgra);

    IOSurfaceRef nv_s = msr_surface_create_nv12(640, 480, false);
    IOSurfaceRef nv_d = msr_surface_create_nv12(640, 480, false);
    IOSurfaceLock(nv_s, 0, NULL);
    int bpr = (int)IOSurfaceGetBytesPerRowOfPlane(nv_s, 0);
    uint8_t *yb = (uint8_t *)IOSurfaceGetBaseAddressOfPlane(nv_s, 0);
    for (int y = 0; y < 480; y++) {
        for (int x = 0; x < 640; x++) {
            int v = (((x / 32) ^ (y / 32)) & 1 ? 180 : 60) + (int)(15.0 * sin(x * 0.3));
            yb[y * bpr + x] = (uint8_t)(v < 16 ? 16 : (v > 235 ? 235 : v));
        }
    }
    IOSurfaceUnlock(nv_s, 0, NULL);

    CHECK(msr_enhance_nv12(ctx, nv_s, nv_d) == 0, "EnhanceEnable succeeds on NV12 with ASE enabled");
    IOSurfaceLock(nv_s, kIOSurfaceLockReadOnly, NULL);
    IOSurfaceLock(nv_d, kIOSurfaceLockReadOnly, NULL);
    const uint8_t *ys = (const uint8_t *)IOSurfaceGetBaseAddressOfPlane(nv_s, 0);
    const uint8_t *yd = (const uint8_t *)IOSurfaceGetBaseAddressOfPlane(nv_d, 0);
    int mod = 0;
    for (int y = 0; y < 480; y++)
        for (int x = 0; x < 640; x++)
            if (ys[y * bpr + x] != yd[y * bpr + x]) mod++;
    IOSurfaceUnlock(nv_s, kIOSurfaceLockReadOnly, NULL);
    IOSurfaceUnlock(nv_d, kIOSurfaceLockReadOnly, NULL);
    CHECK(mod > 1000, "NV12 enhancer modified %d luma pixels", mod);

    CFRelease(bgra_s); CFRelease(bgra_d); CFRelease(nv_s); CFRelease(nv_d);
}

static void test_histogram(msr_ctx_t *ctx) {
    printf("\nTest 3: HCU v2 Hardware 3x128-bin Histogram\n");
    IOSurfaceRef src = msr_surface_create_bgra(1920, 1080);
    IOSurfaceLock(src, 0, NULL);
    int bpr = (int)IOSurfaceGetBytesPerRow(src);
    uint8_t *base = (uint8_t *)IOSurfaceGetBaseAddress(src);
    for (int y = 0; y < 1080; y++) {
        uint8_t *row = base + y * bpr;
        for (int x = 0; x < 1920; x++) {
            uint8_t v = (x < 960) ? 40 : 214; // bin 20 and bin 107
            row[x*4+0] = row[x*4+1] = row[x*4+2] = v; row[x*4+3] = 255;
        }
    }
    IOSurfaceUnlock(src, 0, NULL);

    msr_histogram_t hist;
    CHECK(msr_histogram(ctx, src, NULL, NULL, &hist) == 0, "msr_histogram succeeded");
    CHECK(hist.num_bins == 128, "Returned 128 bins (got %u)", hist.num_bins);
    CHECK(hist.channel_sums[0] == 2073600 && hist.channel_sums[1] == 2073600 && hist.channel_sums[2] == 2073600,
          "Exact 2,073,600 pixel sum across all 3 channels (%llu, %llu, %llu)",
          (unsigned long long)hist.channel_sums[0],
          (unsigned long long)hist.channel_sums[1],
          (unsigned long long)hist.channel_sums[2]);
    CHECK(hist.bins[0][20] == 1036800 && hist.bins[0][107] == 1036800,
          "Exact 50/50 split in bin20=%u and bin107=%u", hist.bins[0][20], hist.bins[0][107]);
    CFRelease(src);
}

static void test_fp16_conv2d(msr_ctx_t *ctx) {
    printf("\nTest 4: Exact Signed 15x9 Separable Conv2D on FP16 ('RGhA')\n");
    IOSurfaceRef src = msr_surface_create_fp16(128, 128);
    IOSurfaceRef dst = msr_surface_create_fp16(128, 128);

    IOSurfaceLock(src, 0, NULL);
    memset(IOSurfaceGetBaseAddress(src), 0, IOSurfaceGetAllocSize(src));
    uint16_t *imp = (uint16_t *)((uint8_t *)IOSurfaceGetBaseAddress(src) + 64 * IOSurfaceGetBytesPerRow(src)) + 64 * 4;
    imp[0] = imp[1] = imp[2] = imp[3] = f2h(1.0f);
    IOSurfaceUnlock(src, 0, NULL);

    // True mathematical convolution of unit impulse at (64,64) with (hk, vk) must produce
    // out[64 + dy, 64 + dx] == vk[dy + 1] * hk[dx + 2]
    float hk[5] = { -0.5f, 0.25f, 1.0f, 0.75f, -0.125f };
    float vk[3] = { -0.25f, 1.0f, 0.5f };

    CHECK(msr_conv2d_separable(ctx, src, dst, hk, 5, vk, 3) == 0, "msr_conv2d_separable succeeded on FP16");

    IOSurfaceLock(dst, kIOSurfaceLockReadOnly, NULL);
    int bpr = (int)IOSurfaceGetBytesPerRow(dst);
    uint8_t *base = (uint8_t *)IOSurfaceGetBaseAddress(dst);
    float max_err = 0.0f;
    for (int dy = -1; dy <= 1; dy++) {
        uint16_t *row = (uint16_t *)(base + (64 + dy) * bpr);
        for (int dx = -2; dx <= 2; dx++) {
            float got = h2f(row[(64 + dx) * 4 + 0]);
            float exp_v = vk[dy + 1] * hk[dx + 2];
            float err = fabsf(got - exp_v);
            if (err > max_err) max_err = err;
        }
    }
    IOSurfaceUnlock(dst, kIOSurfaceLockReadOnly, NULL);
    CHECK(max_err < 0.002f, "Signed 2D outer-product matches exact float math (max_err=%.5f)", max_err);

    CFRelease(src); CFRelease(dst);
}

static void test_rotations(msr_ctx_t *ctx) {
    printf("\nTest 5: Hardware Symmetric Transforms (all 7 modes)\n");
    IOSurfaceRef src = msr_surface_create_bgra(256, 128);
    IOSurfaceRef dst_same = msr_surface_create_bgra(256, 128);
    IOSurfaceRef dst_rot = msr_surface_create_bgra(128, 256);
    int ok_count = 0;
    for (int tf = 1; tf <= 7; tf++) {
        msr_transform_opts_t opt = { .transform = (msr_transform_t)tf };
        IOSurfaceRef dst = (tf >= 4) ? dst_rot : dst_same;
        if (msr_transform(ctx, src, dst, &opt) == 0) ok_count++;
    }
    CHECK(ok_count == 7, "All 7 hardware rotate/flip modes succeeded (%d/7)", ok_count);
    CFRelease(src); CFRelease(dst_same); CFRelease(dst_rot);
}

int main(void) {
    msr_ctx_t *ctx = msr_open();
    if (!ctx) {
        fprintf(stderr, "Failed to open MSR accelerator.\n");
        return 1;
    }

    test_ase_zero_ringing(ctx);
    test_enhance_nv12(ctx);
    test_histogram(ctx);
    test_fp16_conv2d(ctx);
    test_rotations(ctx);

    msr_close(ctx);
    printf("\n========================================\n");
    printf("Results: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
