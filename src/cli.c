#include "apple_msr.h"

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <math.h>
#include <mach/mach_time.h>
#include <sys/sysctl.h>
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <ImageIO/ImageIO.h>

static double now_sec(void) {
    static mach_timebase_info_data_t tb = {0};
    if (tb.denom == 0) mach_timebase_info(&tb);
    return (double)mach_absolute_time() * (double)tb.numer / (double)tb.denom / 1e9;
}

static IOSurfaceRef load_image_to_bgra(const char *path) {
    CFStringRef cfpath = CFStringCreateWithCString(NULL, path, kCFStringEncodingUTF8);
    CFURLRef url = CFURLCreateWithFileSystemPath(NULL, cfpath, kCFURLPOSIXPathStyle, false);
    CFRelease(cfpath);
    if (!url) return NULL;

    CGImageSourceRef src = CGImageSourceCreateWithURL(url, NULL);
    CFRelease(url);
    if (!src) return NULL;

    CGImageRef img = CGImageSourceCreateImageAtIndex(src, 0, NULL);
    CFRelease(src);
    if (!img) return NULL;

    int w = (int)CGImageGetWidth(img);
    int h = (int)CGImageGetHeight(img);
    IOSurfaceRef surf = msr_surface_create_bgra(w, h);
    if (!surf) {
        CGImageRelease(img);
        return NULL;
    }

    IOSurfaceLock(surf, 0, NULL);
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGContextRef cg = CGBitmapContextCreate(
        IOSurfaceGetBaseAddress(surf),
        (size_t)w, (size_t)h, 8,
        IOSurfaceGetBytesPerRow(surf),
        cs,
        kCGBitmapByteOrder32Little | kCGImageAlphaPremultipliedFirst);
    CGColorSpaceRelease(cs);

    if (cg) {
        CGContextDrawImage(cg, CGRectMake(0, 0, w, h), img);
        CGContextRelease(cg);
    }
    IOSurfaceUnlock(surf, 0, NULL);
    CGImageRelease(img);
    return surf;
}

static bool save_bgra_to_png(IOSurfaceRef surf, const char *path) {
    int w = (int)IOSurfaceGetWidth(surf);
    int h = (int)IOSurfaceGetHeight(surf);
    size_t bpr = IOSurfaceGetBytesPerRow(surf);

    IOSurfaceLock(surf, kIOSurfaceLockReadOnly, NULL);
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGContextRef cg = CGBitmapContextCreate(
        IOSurfaceGetBaseAddress(surf),
        (size_t)w, (size_t)h, 8, bpr, cs,
        kCGBitmapByteOrder32Little | kCGImageAlphaPremultipliedFirst);
    CGColorSpaceRelease(cs);
    if (!cg) {
        IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, NULL);
        return false;
    }

    CGImageRef img = CGBitmapContextCreateImage(cg);
    CGContextRelease(cg);
    IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, NULL);
    if (!img) return false;

    CFStringRef cfpath = CFStringCreateWithCString(NULL, path, kCFStringEncodingUTF8);
    CFURLRef url = CFURLCreateWithFileSystemPath(NULL, cfpath, kCFURLPOSIXPathStyle, false);
    CFRelease(cfpath);

    CGImageDestinationRef dst = CGImageDestinationCreateWithURL(url, CFSTR("public.png"), 1, NULL);
    CFRelease(url);
    if (!dst) {
        CGImageRelease(img);
        return false;
    }
    CGImageDestinationAddImage(dst, img, NULL);
    bool ok = CGImageDestinationFinalize(dst);
    CFRelease(dst);
    CGImageRelease(img);
    return ok;
}

static void print_sysctl_str(const char *label, const char *key) {
    char buf[128] = {0};
    size_t sz = sizeof(buf) - 1;
    if (sysctlbyname(key, buf, &sz, NULL, 0) == 0) {
        printf("  %-22s: %s\n", label, buf);
    }
}

static int cmd_info(msr_ctx_t *ctx) {
    const msr_caps_t *c = msr_get_caps(ctx);
    printf("apple-msr / Apple Silicon MSR Capabilities\n");
    printf("------------------------------------\n");
    print_sysctl_str("SoC", "machdep.cpu.brand_string");
    print_sysctl_str("Model", "hw.model");
    print_sysctl_str("macOS", "kern.osproductversion");
    printf("  %-22s: v%d (directional=%s, enhance=%s)\n",
           "ASE Engine", c->ase_api_version,
           c->has_directional_scaling ? "yes" : "no",
           c->has_enhancement ? "yes" : "no");
    printf("  %-22s: v%d (%d bins x 3 channels)\n",
           "HCU Histogram", c->hcu_api_version, c->histogram_bins);
    printf("  %-22s: v%d (hdr=%s, film_grain=%s)\n",
           "HDR / Effects", c->hdr_api_version,
           c->has_hdr ? "yes" : "no",
           c->has_film_grain ? "yes" : "no");
    printf("  %-22s: %dx%d taps, %dx%d phases, Q%d.%d signed fixed-point\n",
           "Custom Conv2D FIR", c->h_taps, c->v_taps,
           c->h_phases, c->v_phases, c->coeff_pre_bits, c->coeff_post_bits);
    printf("  %-22s: up to %dx%d (max upscale %dx H x %dx V)\n",
           "Surface Limits", c->max_src_width, c->max_src_height,
           c->max_h_upscale, c->max_v_upscale);
    printf("  %-22s: fp16=%s, lossless_comp=%s, rotation=%s\n",
           "Formats & DMA",
           c->has_fp16 ? "yes" : "no",
           c->has_compression ? "yes" : "no",
           c->has_rotation ? "yes" : "no");
    return 0;
}

static void fill_step_edge_bgra(IOSurfaceRef s, uint8_t lo, uint8_t hi) {
    IOSurfaceLock(s, 0, NULL);
    int w = (int)IOSurfaceGetWidth(s), h = (int)IOSurfaceGetHeight(s);
    int bpr = (int)IOSurfaceGetBytesPerRow(s);
    uint8_t *base = (uint8_t *)IOSurfaceGetBaseAddress(s);
    for (int y = 0; y < h; y++) {
        uint8_t *row = base + y * bpr;
        for (int x = 0; x < w; x++) {
            uint8_t v = (y < h / 2) ? ((x < w / 2) ? lo : hi) : (((x - w / 2) < (y - h / 2)) ? lo : hi);
            row[x * 4 + 0] = v;
            row[x * 4 + 1] = v;
            row[x * 4 + 2] = v;
            row[x * 4 + 3] = 255;
        }
    }
    IOSurfaceUnlock(s, 0, NULL);
}

static void measure_ringing(IOSurfaceRef s, uint8_t lo, uint8_t hi, int *under_out, int *over_out) {
    IOSurfaceLock(s, kIOSurfaceLockReadOnly, NULL);
    int w = (int)IOSurfaceGetWidth(s), h = (int)IOSurfaceGetHeight(s);
    int bpr = (int)IOSurfaceGetBytesPerRow(s);
    const uint8_t *base = (const uint8_t *)IOSurfaceGetBaseAddress(s);
    int under = 0, over = 0;
    for (int y = 32; y < h - 32; y++) {
        const uint8_t *row = base + y * bpr;
        for (int x = 32; x < w - 32; x++) {
            uint8_t v = row[x * 4 + 1];
            if (v < lo && (lo - v) > under) under = lo - v;
            if (v > hi && (v - hi) > over) over = v - hi;
        }
    }
    IOSurfaceUnlock(s, kIOSurfaceLockReadOnly, NULL);
    *under_out = under;
    *over_out = over;
}

static void fill_textured_nv12(IOSurfaceRef s) {
    IOSurfaceLock(s, 0, NULL);
    int w = (int)IOSurfaceGetWidthOfPlane(s, 0), h = (int)IOSurfaceGetHeightOfPlane(s, 0);
    int bpr = (int)IOSurfaceGetBytesPerRowOfPlane(s, 0);
    uint8_t *yb = (uint8_t *)IOSurfaceGetBaseAddressOfPlane(s, 0);
    for (int y = 0; y < h; y++) {
        uint8_t *row = yb + y * bpr;
        for (int x = 0; x < w; x++) {
            int base = ((x / 64) ^ (y / 64)) & 1 ? 180 : 60;
            int wave = (int)(20.0 * sin(x * 0.25) * cos(y * 0.25));
            int v = base + wave;
            row[x] = (uint8_t)(v < 16 ? 16 : (v > 235 ? 235 : v));
        }
    }
    int uvw = (int)IOSurfaceGetWidthOfPlane(s, 1), uvh = (int)IOSurfaceGetHeightOfPlane(s, 1);
    int uvbpr = (int)IOSurfaceGetBytesPerRowOfPlane(s, 1);
    uint8_t *uvb = (uint8_t *)IOSurfaceGetBaseAddressOfPlane(s, 1);
    for (int y = 0; y < uvh; y++) {
        uint8_t *row = uvb + y * uvbpr;
        for (int x = 0; x < uvw; x++) {
            row[x * 2 + 0] = 128;
            row[x * 2 + 1] = 128;
        }
    }
    IOSurfaceUnlock(s, 0, NULL);
}

static int cmd_bench(msr_ctx_t *ctx) {
    msr_power_t *pwr = msr_power_open();
    printf("Running live Apple Silicon MSR benchmark suite (0%% GPU)...\n\n");

    IOSurfaceRef s1080 = msr_surface_create_bgra(1920, 1080);
    IOSurfaceRef d1080 = msr_surface_create_bgra(1920, 1080);
    IOSurfaceRef d4k = msr_surface_create_bgra(3840, 2160);
    fill_step_edge_bgra(s1080, 40, 215);

    // 1. Standard Polyphase Sinc 1080p -> 4K
    int N = 150;
    for (int i = 0; i < 10; i++) msr_upscale_polyphase(ctx, s1080, d4k);
    msr_power_sample_t ps_std = {0};
    if (pwr) msr_power_begin(pwr);
    double t0 = now_sec();
    for (int i = 0; i < N; i++) msr_upscale_polyphase(ctx, s1080, d4k);
    double dt = now_sec() - t0;
    if (pwr) msr_power_end(pwr, &ps_std);
    int u_std = 0, o_std = 0;
    measure_ringing(d4k, 40, 215, &u_std, &o_std);
    printf("[1] Polyphase Sinc 1080p->4K BGRA : %6.1f FPS (%5.2f ms) | Ringing: %d/%d LSB | MSR: %.3f W\n",
           N / dt, dt * 1000.0 / N, u_std, o_std, ps_std.msr_watts);

    // 2. MSR_ASE_CORE Directional Upscale 1080p -> 4K
    for (int i = 0; i < 10; i++) msr_upscale_ase(ctx, s1080, d4k);
    msr_power_sample_t ps_ase = {0};
    if (pwr) msr_power_begin(pwr);
    t0 = now_sec();
    for (int i = 0; i < N; i++) msr_upscale_ase(ctx, s1080, d4k);
    dt = now_sec() - t0;
    if (pwr) msr_power_end(pwr, &ps_ase);
    int u_ase = 0, o_ase = 0;
    measure_ringing(d4k, 40, 215, &u_ase, &o_ase);
    double delta_pct = ps_std.msr_watts > 0 ? 100.0 * (ps_ase.msr_watts - ps_std.msr_watts) / ps_std.msr_watts : 0.0;
    printf("[2] MSR_ASE_CORE   1080p->4K BGRA : %6.1f FPS (%5.2f ms) | Ringing: %d/%d LSB | MSR: %.3f W (%+.1f%%)\n",
           N / dt, dt * 1000.0 / N, u_ase, o_ase, ps_ase.msr_watts, delta_pct);

    // 3. MSR_ASE_CORE Hardware Enhancer 4K 1:1 NV12
    IOSurfaceRef nv_s = msr_surface_create_nv12(3840, 2160, false);
    IOSurfaceRef nv_d = msr_surface_create_nv12(3840, 2160, false);
    fill_textured_nv12(nv_s);
    int N2 = 40;
    for (int i = 0; i < 5; i++) msr_enhance_nv12(ctx, nv_s, nv_d);
    msr_power_sample_t ps_enh = {0};
    if (pwr) msr_power_begin(pwr);
    t0 = now_sec();
    for (int i = 0; i < N2; i++) msr_enhance_nv12(ctx, nv_s, nv_d);
    dt = now_sec() - t0;
    if (pwr) msr_power_end(pwr, &ps_enh);
    printf("[3] MSR_ASE_CORE   4K 1:1 Enhance : %6.1f FPS (%5.2f ms) | YCbCr NV12      | MSR: %.3f W\n",
           N2 / dt, dt * 1000.0 / N2, ps_enh.msr_watts);

    // 4. HCU v2 3x128-bin Hardware Histogram 1080p
    msr_histogram_t hist;
    for (int i = 0; i < 10; i++) msr_histogram(ctx, s1080, d1080, NULL, &hist);
    t0 = now_sec();
    for (int i = 0; i < N; i++) msr_histogram(ctx, s1080, d1080, NULL, &hist);
    dt = now_sec() - t0;
    printf("[4] HCU v2 3x128   1080p Histogram: %6.1f FPS (%5.2f ms) | Sum: %llu px\n",
           N / dt, dt * 1000.0 / N, (unsigned long long)hist.channel_sums[0]);

    // 5. Signed 15x9 Separable Conv2D on FP16 1080p
    IOSurfaceRef fp_s = msr_surface_create_fp16(1920, 1080);
    IOSurfaceRef fp_d = msr_surface_create_fp16(1920, 1080);
    float hk[15] = {0.02f,0.03f,0.05f,0.07f,0.09f,0.11f,0.13f,0.14f,0.13f,0.11f,0.09f,0.07f,0.05f,0.03f,0.02f};
    float vk[9]  = {0.05f,0.08f,0.12f,0.16f,0.18f,0.16f,0.12f,0.08f,0.05f};
    for (int i = 0; i < 5; i++) msr_conv2d_separable(ctx, fp_s, fp_d, hk, 15, vk, 9);
    t0 = now_sec();
    for (int i = 0; i < N; i++) msr_conv2d_separable(ctx, fp_s, fp_d, hk, 15, vk, 9);
    dt = now_sec() - t0;
    printf("[5] MSR 15x9 Conv2D 1080p FP16    : %6.1f FPS (%5.2f ms) | 64-bit RGhA\n",
           N / dt, dt * 1000.0 / N);

    CFRelease(fp_s); CFRelease(fp_d);
    CFRelease(nv_s); CFRelease(nv_d);
    CFRelease(s1080); CFRelease(d1080); CFRelease(d4k);
    if (pwr) msr_power_close(pwr);
    return 0;
}

static int cmd_upscale(msr_ctx_t *ctx, int argc, char **argv) {
    if (argc < 4) {
        fprintf(stderr, "Usage: apple-msr upscale <in> <out.png> [--scale 2.0 | --width W --height H] [--ase|--std|--nearest]\n");
        return 1;
    }
    const char *in_path = argv[2];
    const char *out_path = argv[3];
    double scale = 2.0;
    int dst_w = 0, dst_h = 0;
    msr_filter_t filter = MSR_FILTER_ASE_DIRECTIONAL;

    for (int i = 4; i < argc; i++) {
        if (strcmp(argv[i], "--scale") == 0 && i + 1 < argc) scale = atof(argv[++i]);
        else if (strcmp(argv[i], "--width") == 0 && i + 1 < argc) dst_w = atoi(argv[++i]);
        else if (strcmp(argv[i], "--height") == 0 && i + 1 < argc) dst_h = atoi(argv[++i]);
        else if (strcmp(argv[i], "--ase") == 0) filter = MSR_FILTER_ASE_DIRECTIONAL;
        else if (strcmp(argv[i], "--std") == 0) filter = MSR_FILTER_POLYPHASE;
        else if (strcmp(argv[i], "--nearest") == 0) filter = MSR_FILTER_NEAREST;
    }

    IOSurfaceRef src = load_image_to_bgra(in_path);
    if (!src) { fprintf(stderr, "Failed to load image: %s\n", in_path); return 1; }
    int sw = (int)IOSurfaceGetWidth(src), sh = (int)IOSurfaceGetHeight(src);
    if (dst_w <= 0) dst_w = (int)lround(sw * scale);
    if (dst_h <= 0) dst_h = (int)lround(sh * scale);

    IOSurfaceRef dst = msr_surface_create_bgra(dst_w, dst_h);
    msr_transform_opts_t opts = { .filter = filter, .force_max_speed = true };
    double t0 = now_sec();
    int r = msr_transform(ctx, src, dst, &opts);
    double ms = (now_sec() - t0) * 1000.0;
    if (r != 0) {
        fprintf(stderr, "msr_transform failed: 0x%08x\n", r);
        CFRelease(src); CFRelease(dst);
        return 1;
    }
    bool ok = save_bgra_to_png(dst, out_path);
    printf("Upscaled %dx%d -> %dx%d (%s) in %.2f ms -> %s\n",
           sw, sh, dst_w, dst_h,
           filter == MSR_FILTER_ASE_DIRECTIONAL ? "MSR_ASE_CORE" :
           (filter == MSR_FILTER_NEAREST ? "Nearest" : "Polyphase"),
           ms, ok ? out_path : "SAVE FAILED");
    CFRelease(src); CFRelease(dst);
    return ok ? 0 : 1;
}

static int cmd_enhance(msr_ctx_t *ctx, int argc, char **argv) {
    if (argc < 4) {
        fprintf(stderr, "Usage: apple-msr enhance <in> <out.png>\n");
        return 1;
    }
    IOSurfaceRef src = load_image_to_bgra(argv[2]);
    if (!src) { fprintf(stderr, "Failed to load image: %s\n", argv[2]); return 1; }
    int w = (int)IOSurfaceGetWidth(src), h = (int)IOSurfaceGetHeight(src);
    IOSurfaceRef dst = msr_surface_create_bgra(w, h);

    double t0 = now_sec();
    int r = msr_enhance_bgra(ctx, src, dst);
    double ms = (now_sec() - t0) * 1000.0;
    if (r != 0) {
        fprintf(stderr, "msr_enhance_bgra failed: 0x%08x\n", r);
        CFRelease(src); CFRelease(dst);
        return 1;
    }
    bool ok = save_bgra_to_png(dst, argv[3]);
    printf("MSR_ASE_CORE enhanced %dx%d in %.2f ms -> %s\n", w, h, ms, ok ? argv[3] : "SAVE FAILED");
    CFRelease(src); CFRelease(dst);
    return ok ? 0 : 1;
}

static int cmd_conv2d(msr_ctx_t *ctx, int argc, char **argv) {
    if (argc < 4) {
        fprintf(stderr, "Usage: apple-msr conv2d <in> <out.png> [--kernel sharpen|blur|blur15|box|sobelx]\n");
        return 1;
    }
    const char *kname = "sharpen";
    for (int i = 4; i < argc; i++) {
        if (strcmp(argv[i], "--kernel") == 0 && i + 1 < argc) kname = argv[++i];
    }

    float hk[15] = {0}, vk[9] = {0};
    int hl = 1, vl = 1;
    if (strcmp(kname, "sharpen") == 0) {
        float k[3] = { -0.5f, 2.0f, -0.5f };
        memcpy(hk, k, sizeof(k)); hl = 3;
        vk[0] = 1.0f; vl = 1;
    } else if (strcmp(kname, "blur") == 0) {
        float k[7] = { 0.03f, 0.11f, 0.22f, 0.28f, 0.22f, 0.11f, 0.03f };
        memcpy(hk, k, sizeof(k)); hl = 7;
        memcpy(vk, k, sizeof(k)); vl = 7;
    } else if (strcmp(kname, "blur15") == 0) {
        // Full 15x9 Gaussian sigma=3.0
        float sh = 0, sv = 0;
        for (int i = 0; i < 15; i++) { float x = (float)(i - 7); hk[i] = expf(-0.5f * x * x / 9.0f); sh += hk[i]; }
        for (int i = 0; i < 15; i++) hk[i] /= sh;
        for (int i = 0; i < 9; i++) { float y = (float)(i - 4); vk[i] = expf(-0.5f * y * y / 4.0f); sv += vk[i]; }
        for (int i = 0; i < 9; i++) vk[i] /= sv;
        hl = 15; vl = 9;
    } else if (strcmp(kname, "box") == 0) {
        for (int i = 0; i < 9; i++) { hk[i] = 1.0f / 9.0f; vk[i] = 1.0f / 9.0f; }
        hl = 9; vl = 9;
    } else if (strcmp(kname, "sobelx") == 0) {
        float gx[3] = { -1.0f, 0.0f, 1.0f };
        float gy[3] = { 0.25f, 0.5f, 0.25f };
        memcpy(hk, gx, sizeof(gx)); hl = 3;
        memcpy(vk, gy, sizeof(gy)); vl = 3;
    } else {
        fprintf(stderr, "Unknown kernel: %s\n", kname);
        return 1;
    }

    IOSurfaceRef src = load_image_to_bgra(argv[2]);
    if (!src) { fprintf(stderr, "Failed to load image: %s\n", argv[2]); return 1; }
    int w = (int)IOSurfaceGetWidth(src), h = (int)IOSurfaceGetHeight(src);
    IOSurfaceRef dst = msr_surface_create_bgra(w, h);

    double t0 = now_sec();
    int r = msr_conv2d_separable(ctx, src, dst, hk, hl, vk, vl);
    double ms = (now_sec() - t0) * 1000.0;
    if (r != 0) {
        fprintf(stderr, "msr_conv2d_separable failed: 0x%08x\n", r);
        CFRelease(src); CFRelease(dst);
        return 1;
    }
    bool ok = save_bgra_to_png(dst, argv[3]);
    printf("Hardware %dx%d Conv2D (%s) on %dx%d in %.2f ms -> %s\n",
           hl, vl, kname, w, h, ms, ok ? argv[3] : "SAVE FAILED");
    CFRelease(src); CFRelease(dst);
    return ok ? 0 : 1;
}

static int cmd_hist(msr_ctx_t *ctx, int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "Usage: apple-msr hist <image>\n");
        return 1;
    }
    IOSurfaceRef src = load_image_to_bgra(argv[2]);
    if (!src) { fprintf(stderr, "Failed to load image: %s\n", argv[2]); return 1; }
    int w = (int)IOSurfaceGetWidth(src), h = (int)IOSurfaceGetHeight(src);

    msr_histogram_t hist;
    double t0 = now_sec();
    int r = msr_histogram(ctx, src, NULL, NULL, &hist);
    double ms = (now_sec() - t0) * 1000.0;
    CFRelease(src);
    if (r != 0) { fprintf(stderr, "msr_histogram failed: 0x%08x\n", r); return 1; }

    printf("HCU v2 Hardware Histogram (%dx%d = %d px) in %.2f ms:\n", w, h, w * h, ms);
    const char *bars[] = { " ", ".", ":", "-", "=", "+", "*", "#", "@" };
    for (int c = 0; c < 3; c++) {
        // Downsample 128 bins -> 64 columns for clean terminal visualization
        uint64_t cols[64] = {0}, maxc = 1;
        for (int i = 0; i < 64; i++) {
            cols[i] = hist.bins[c][i * 2] + hist.bins[c][i * 2 + 1];
            if (cols[i] > maxc) maxc = cols[i];
        }
        printf("  Ch%d (sum=%7llu): |", c, (unsigned long long)hist.channel_sums[c]);
        for (int i = 0; i < 64; i++) {
            int lvl = (int)((cols[i] * 8 + maxc - 1) / maxc);
            if (cols[i] == 0) lvl = 0;
            if (lvl > 8) lvl = 8;
            printf("%s", bars[lvl]);
        }
        printf("|\n");
    }
    return 0;
}

static int cmd_rotate(msr_ctx_t *ctx, int argc, char **argv) {
    if (argc < 4) {
        fprintf(stderr, "Usage: apple-msr rotate <in> <out.png> --op <90|180|270|fliph|flipv>\n");
        return 1;
    }
    const char *op = "90";
    for (int i = 4; i < argc; i++) {
        if (strcmp(argv[i], "--op") == 0 && i + 1 < argc) op = argv[++i];
    }
    msr_transform_t tf = MSR_TRANSFORM_ROTATE_90;
    bool swap_wh = true;
    if (strcmp(op, "90") == 0) { tf = MSR_TRANSFORM_ROTATE_90; swap_wh = true; }
    else if (strcmp(op, "270") == 0) { tf = MSR_TRANSFORM_ROTATE_270; swap_wh = true; }
    else if (strcmp(op, "180") == 0) { tf = MSR_TRANSFORM_ROTATE_180; swap_wh = false; }
    else if (strcmp(op, "fliph") == 0) { tf = MSR_TRANSFORM_FLIP_H; swap_wh = false; }
    else if (strcmp(op, "flipv") == 0) { tf = MSR_TRANSFORM_FLIP_V; swap_wh = false; }
    else { fprintf(stderr, "Unknown op: %s\n", op); return 1; }

    IOSurfaceRef src = load_image_to_bgra(argv[2]);
    if (!src) { fprintf(stderr, "Failed to load image: %s\n", argv[2]); return 1; }
    int sw = (int)IOSurfaceGetWidth(src), sh = (int)IOSurfaceGetHeight(src);
    IOSurfaceRef dst = msr_surface_create_bgra(swap_wh ? sh : sw, swap_wh ? sw : sh);
    msr_transform_opts_t opts = { .transform = tf, .force_max_speed = true };
    double t0 = now_sec();
    int r = msr_transform(ctx, src, dst, &opts);
    double ms = (now_sec() - t0) * 1000.0;
    if (r != 0) { fprintf(stderr, "Transform failed: 0x%08x\n", r); CFRelease(src); CFRelease(dst); return 1; }
    bool ok = save_bgra_to_png(dst, argv[3]);
    printf("Hardware transform (%s) %dx%d -> %dx%d in %.2f ms -> %s\n",
           op, sw, sh, swap_wh ? sh : sw, swap_wh ? sw : sh, ms, ok ? argv[3] : "SAVE FAILED");
    CFRelease(src); CFRelease(dst);
    return ok ? 0 : 1;
}

static void usage(void) {
    printf("apple-msr - Apple Silicon MSR / MSR_ASE_CORE / HCU Coprocessor CLI (0%% GPU)\n\n");
    printf("Commands:\n");
    printf("  apple-msr info                                               Dump silicon MSR capabilities\n");
    printf("  apple-msr bench                                              Run full FPS + wattage benchmark\n");
    printf("  apple-msr upscale <in> <out.png> [--scale 2] [--ase|--std]   Hardware zero-ringing upscaling\n");
    printf("  apple-msr enhance <in> <out.png>                             MSR_ASE_CORE hardware enhancer\n");
    printf("  apple-msr conv2d  <in> <out.png> --kernel <name>             Signed 15x9 hardware Conv2D\n");
    printf("  apple-msr hist    <in>                                       HCU v2 3x128-bin hardware histogram\n");
    printf("  apple-msr rotate  <in> <out.png> --op <90|180|270|fliph|flipv> Hardware rotate/flip\n");
}

int main(int argc, char **argv) {
    if (argc < 2 || strcmp(argv[1], "-h") == 0 || strcmp(argv[1], "--help") == 0) {
        usage();
        return 0;
    }

    msr_ctx_t *ctx = msr_open();
    if (!ctx) {
        fprintf(stderr, "Failed to open AppleM2ScalerCSCDriver via IOSurfaceAccelerator.\n");
        return 1;
    }

    int rc = 0;
    if (strcmp(argv[1], "info") == 0) rc = cmd_info(ctx);
    else if (strcmp(argv[1], "bench") == 0) rc = cmd_bench(ctx);
    else if (strcmp(argv[1], "upscale") == 0) rc = cmd_upscale(ctx, argc, argv);
    else if (strcmp(argv[1], "enhance") == 0) rc = cmd_enhance(ctx, argc, argv);
    else if (strcmp(argv[1], "conv2d") == 0) rc = cmd_conv2d(ctx, argc, argv);
    else if (strcmp(argv[1], "hist") == 0) rc = cmd_hist(ctx, argc, argv);
    else if (strcmp(argv[1], "rotate") == 0) rc = cmd_rotate(ctx, argc, argv);
    else { usage(); rc = 1; }

    msr_close(ctx);
    return rc;
}
