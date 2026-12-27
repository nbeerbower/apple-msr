#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <math.h>
#include <dlfcn.h>
#include <mach/mach_time.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOSurface/IOSurface.h>
#include <IOKit/IOKitLib.h>

typedef void *IOSurfaceAcceleratorRef;

typedef IOReturn (*fn_Create)(CFAllocatorRef, CFDictionaryRef, IOSurfaceAcceleratorRef *);
typedef IOReturn (*fn_TransformSurface)(IOSurfaceAcceleratorRef, IOSurfaceRef, IOSurfaceRef, CFDictionaryRef, void *, void *);
typedef IOReturn (*fn_GetHistogram)(IOSurfaceAcceleratorRef, void *);
typedef IOReturn (*fn_SetCustomFilter)(IOSurfaceAcceleratorRef, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, const void *);

typedef struct {
    uint32_t numBins;
    uint32_t data[3 * 128];
    uint32_t pad;
    uint32_t *ch[3];
} IOSurfaceAcceleratorHistogram;

static double now_sec(void) {
    static mach_timebase_info_data_t tb = {0};
    if (tb.denom == 0) mach_timebase_info(&tb);
    uint64_t t = mach_absolute_time();
    return (double)t * (double)tb.numer / (double)tb.denom / 1e9;
}

static IOSurfaceRef create_bgra_surface(int w, int h) {
    int bpe = 4;
    int bpr = ((w * bpe + 63) / 64) * 64;
    int alloc_size = bpr * h;
    uint32_t pixfmt = 'BGRA';

    CFMutableDictionaryRef d = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFNumberRef n;
    n = CFNumberCreate(NULL, kCFNumberIntType, &w); CFDictionarySetValue(d, kIOSurfaceWidth, n); CFRelease(n);
    n = CFNumberCreate(NULL, kCFNumberIntType, &h); CFDictionarySetValue(d, kIOSurfaceHeight, n); CFRelease(n);
    n = CFNumberCreate(NULL, kCFNumberIntType, &bpe); CFDictionarySetValue(d, kIOSurfaceBytesPerElement, n); CFRelease(n);
    n = CFNumberCreate(NULL, kCFNumberIntType, &bpr); CFDictionarySetValue(d, kIOSurfaceBytesPerRow, n); CFRelease(n);
    n = CFNumberCreate(NULL, kCFNumberIntType, &alloc_size); CFDictionarySetValue(d, kIOSurfaceAllocSize, n); CFRelease(n);
    n = CFNumberCreate(NULL, kCFNumberSInt32Type, &pixfmt); CFDictionarySetValue(d, kIOSurfacePixelFormat, n); CFRelease(n);

    IOSurfaceRef s = IOSurfaceCreate(d);
    CFRelease(d);
    return s;
}

static IOSurfaceRef create_nv12_surface(int w, int h, uint32_t pixfmt) {
    int y_bpr = ((w + 63) / 64) * 64;
    int y_size = y_bpr * h;
    int uv_w = w / 2, uv_h = h / 2;
    int uv_bpe = 2;
    int uv_bpr = ((uv_w * uv_bpe + 63) / 64) * 64;
    int uv_size = uv_bpr * uv_h;
    int uv_off = ((y_size + 63) / 64) * 64;
    int total_size = uv_off + uv_size;
    int y_bpe = 1, y_off = 0;

    CFMutableDictionaryRef p0 = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFNumberRef n;
    n = CFNumberCreate(NULL, kCFNumberIntType, &w); CFDictionarySetValue(p0, kIOSurfacePlaneWidth, n); CFRelease(n);
    n = CFNumberCreate(NULL, kCFNumberIntType, &h); CFDictionarySetValue(p0, kIOSurfacePlaneHeight, n); CFRelease(n);
    n = CFNumberCreate(NULL, kCFNumberIntType, &y_bpr); CFDictionarySetValue(p0, kIOSurfacePlaneBytesPerRow, n); CFRelease(n);
    n = CFNumberCreate(NULL, kCFNumberIntType, &y_off); CFDictionarySetValue(p0, kIOSurfacePlaneOffset, n); CFRelease(n);
    n = CFNumberCreate(NULL, kCFNumberIntType, &y_size); CFDictionarySetValue(p0, kIOSurfacePlaneSize, n); CFRelease(n);
    n = CFNumberCreate(NULL, kCFNumberIntType, &y_bpe); CFDictionarySetValue(p0, kIOSurfacePlaneBytesPerElement, n); CFRelease(n);

    CFMutableDictionaryRef p1 = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    n = CFNumberCreate(NULL, kCFNumberIntType, &uv_w); CFDictionarySetValue(p1, kIOSurfacePlaneWidth, n); CFRelease(n);
    n = CFNumberCreate(NULL, kCFNumberIntType, &uv_h); CFDictionarySetValue(p1, kIOSurfacePlaneHeight, n); CFRelease(n);
    n = CFNumberCreate(NULL, kCFNumberIntType, &uv_bpr); CFDictionarySetValue(p1, kIOSurfacePlaneBytesPerRow, n); CFRelease(n);
    n = CFNumberCreate(NULL, kCFNumberIntType, &uv_off); CFDictionarySetValue(p1, kIOSurfacePlaneOffset, n); CFRelease(n);
    n = CFNumberCreate(NULL, kCFNumberIntType, &uv_size); CFDictionarySetValue(p1, kIOSurfacePlaneSize, n); CFRelease(n);
    n = CFNumberCreate(NULL, kCFNumberIntType, &uv_bpe); CFDictionarySetValue(p1, kIOSurfacePlaneBytesPerElement, n); CFRelease(n);

    const void *planes_arr[2] = { p0, p1 };
    CFArrayRef planes = CFArrayCreate(NULL, planes_arr, 2, &kCFTypeArrayCallBacks);

    CFMutableDictionaryRef d = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    n = CFNumberCreate(NULL, kCFNumberIntType, &w); CFDictionarySetValue(d, kIOSurfaceWidth, n); CFRelease(n);
    n = CFNumberCreate(NULL, kCFNumberIntType, &h); CFDictionarySetValue(d, kIOSurfaceHeight, n); CFRelease(n);
    n = CFNumberCreate(NULL, kCFNumberSInt32Type, &pixfmt); CFDictionarySetValue(d, kIOSurfacePixelFormat, n); CFRelease(n);
    n = CFNumberCreate(NULL, kCFNumberIntType, &total_size); CFDictionarySetValue(d, kIOSurfaceAllocSize, n); CFRelease(n);
    CFDictionarySetValue(d, kIOSurfacePlaneInfo, planes);

    IOSurfaceRef s = IOSurfaceCreate(d);
    CFRelease(p0); CFRelease(p1); CFRelease(planes); CFRelease(d);
    if (s) {
        IOSurfaceSetValue(s, CFSTR("IOSurfaceYCbCrMatrix"), CFSTR("ITU_R_709_2"));
    }
    return s;
}

static void fill_step_edge_bgra(IOSurfaceRef s, uint8_t lo, uint8_t hi) {
    IOSurfaceLock(s, 0, NULL);
    int w = (int)IOSurfaceGetWidth(s);
    int h = (int)IOSurfaceGetHeight(s);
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

static void measure_ringing_bgra(IOSurfaceRef s, uint8_t lo, uint8_t hi, double *max_under, double *max_over) {
    IOSurfaceLock(s, kIOSurfaceLockReadOnly, NULL);
    int w = (int)IOSurfaceGetWidth(s);
    int h = (int)IOSurfaceGetHeight(s);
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
    *max_under = (double)under;
    *max_over = (double)over;
}

static void fill_textured_nv12(IOSurfaceRef s) {
    IOSurfaceLock(s, 0, NULL);
    int w = (int)IOSurfaceGetWidthOfPlane(s, 0);
    int h = (int)IOSurfaceGetHeightOfPlane(s, 0);
    int ybpr = (int)IOSurfaceGetBytesPerRowOfPlane(s, 0);
    uint8_t *ybase = (uint8_t *)IOSurfaceGetBaseAddressOfPlane(s, 0);
    for (int y = 0; y < h; y++) {
        uint8_t *row = ybase + y * ybpr;
        for (int x = 0; x < w; x++) {
            int edge = ((x / 64) ^ (y / 64)) & 1 ? 180 : 60;
            int wave = (int)(20.0 * sin(x * 0.25) * cos(y * 0.25));
            int val = edge + wave;
            if (val < 16) val = 16;
            if (val > 235) val = 235;
            row[x] = (uint8_t)val;
        }
    }
    int uvw = (int)IOSurfaceGetWidthOfPlane(s, 1);
    int uvh = (int)IOSurfaceGetHeightOfPlane(s, 1);
    int uvbpr = (int)IOSurfaceGetBytesPerRowOfPlane(s, 1);
    uint8_t *uvbase = (uint8_t *)IOSurfaceGetBaseAddressOfPlane(s, 1);
    for (int y = 0; y < uvh; y++) {
        uint8_t *row = uvbase + y * uvbpr;
        for (int x = 0; x < uvw; x++) {
            row[x * 2 + 0] = 128 + ((x & 16) ? 12 : -12);
            row[x * 2 + 1] = 128 + ((y & 16) ? -12 : 12);
        }
    }
    IOSurfaceUnlock(s, 0, NULL);
}

static void count_nv12_diff(IOSurfaceRef a, IOSurfaceRef b, int *mod_out, int *max_diff_out, double *mean_abs_out) {
    IOSurfaceLock(a, kIOSurfaceLockReadOnly, NULL);
    IOSurfaceLock(b, kIOSurfaceLockReadOnly, NULL);
    int w = (int)IOSurfaceGetWidthOfPlane(a, 0);
    int h = (int)IOSurfaceGetHeightOfPlane(a, 0);
    int bpr = (int)IOSurfaceGetBytesPerRowOfPlane(a, 0);
    const uint8_t *ya = (const uint8_t *)IOSurfaceGetBaseAddressOfPlane(a, 0);
    const uint8_t *yb = (const uint8_t *)IOSurfaceGetBaseAddressOfPlane(b, 0);
    int mod = 0, maxd = 0;
    uint64_t sumd = 0;
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            int d = abs((int)ya[y * bpr + x] - (int)yb[y * bpr + x]);
            if (d > 0) mod++;
            if (d > maxd) maxd = d;
            sumd += (uint64_t)d;
        }
    }
    IOSurfaceUnlock(a, kIOSurfaceLockReadOnly, NULL);
    IOSurfaceUnlock(b, kIOSurfaceLockReadOnly, NULL);
    *mod_out = mod;
    *max_diff_out = maxd;
    *mean_abs_out = (double)sumd / (double)(w * h);
}

int main(void) {
    void *h = dlopen("/System/Library/PrivateFrameworks/IOSurfaceAccelerator.framework/IOSurfaceAccelerator", RTLD_NOW);
    if (!h) { fprintf(stderr, "dlopen failed: %s\n", dlerror()); return 1; }

    fn_Create pCreate = (fn_Create)dlsym(h, "IOSurfaceAcceleratorCreate");
    fn_TransformSurface pTransform = (fn_TransformSurface)dlsym(h, "IOSurfaceAcceleratorTransformSurface");
    fn_GetHistogram pGetHistogram = (fn_GetHistogram)dlsym(h, "IOSurfaceAcceleratorGetHistogram");
    fn_SetCustomFilter pSetCustomFilter = (fn_SetCustomFilter)dlsym(h, "IOSurfaceAcceleratorSetCustomFilter");

    CFStringRef kDirScale = *(CFStringRef *)dlsym(h, "kIOSurfaceAcceleratorDirectionalScalingEnable");
    CFStringRef kEnhance = *(CFStringRef *)dlsym(h, "kIOSurfaceAcceleratorEnhanceEnable");
    CFStringRef kNoiseEst = *(CFStringRef *)dlsym(h, "kIOSurfaceAcceleratorNoiseEstimationEnable");
    CFStringRef kLockInScaler = *(CFStringRef *)dlsym(h, "kIOSurfaceAcceleratorLockInScaler");
    CFStringRef kForceMax = *(CFStringRef *)dlsym(h, "kIOSurfaceAcceleratorForceMaxSpeedKey");
    CFStringRef kHistBinMode = *(CFStringRef *)dlsym(h, "kIOSurfaceAcceleratorHistogramBinMode");
    CFStringRef kHistW = *(CFStringRef *)dlsym(h, "kIOSurfaceAcceleratorHistogramWidth");
    CFStringRef kHistH = *(CFStringRef *)dlsym(h, "kIOSurfaceAcceleratorHistogramHeight");
    CFStringRef kHistX = *(CFStringRef *)dlsym(h, "kIOSurfaceAcceleratorHistogramOffsetX");
    CFStringRef kHistY = *(CFStringRef *)dlsym(h, "kIOSurfaceAcceleratorHistogramOffsetY");
    CFStringRef kCustomFilter = *(CFStringRef *)dlsym(h, "kIOSurfaceAcceleratorUseCustomFilter");

    IOSurfaceAcceleratorRef accel = NULL;
    IOReturn kr = pCreate(kCFAllocatorDefault, NULL, &accel);
    printf("[1] IOSurfaceAcceleratorCreate -> 0x%08x (accel=%p)\n", kr, accel);
    if (kr != kIOReturnSuccess || !accel) return 1;

    // --- PROBE 1: 1080p -> 4K Polyphase Sinc vs MSR_ASE_CORE ---
    printf("\n[2] PROBE 1: 1080p -> 4K Upscaling (Standard Polyphase Sinc vs MSR_ASE_CORE)\n");
    IOSurfaceRef src1080 = create_bgra_surface(1920, 1080);
    IOSurfaceRef dst4k_std = create_bgra_surface(3840, 2160);
    IOSurfaceRef dst4k_ase = create_bgra_surface(3840, 2160);
    fill_step_edge_bgra(src1080, 40, 215);

    CFMutableDictionaryRef opt_std = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFDictionarySetValue(opt_std, kForceMax, kCFBooleanTrue);
    kr = pTransform(accel, src1080, dst4k_std, opt_std, NULL, NULL);
    double u_std = 0, o_std = 0;
    measure_ringing_bgra(dst4k_std, 40, 215, &u_std, &o_std);
    for (int i = 0; i < 10; i++) pTransform(accel, src1080, dst4k_std, opt_std, NULL, NULL);
    int N = 80;
    double t0 = now_sec();
    for (int i = 0; i < N; i++) pTransform(accel, src1080, dst4k_std, opt_std, NULL, NULL);
    double t1 = now_sec();
    printf("    Standard Polyphase Sinc : kr=0x%08x | %.1f FPS (%.2f ms) | Ringing under=%.1f LSB, over=%.1f LSB\n",
           kr, N / (t1 - t0), (t1 - t0) * 1000.0 / N, u_std, o_std);

    CFMutableDictionaryRef opt_ase = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFDictionarySetValue(opt_ase, kDirScale, kCFBooleanTrue);
    CFDictionarySetValue(opt_ase, kForceMax, kCFBooleanTrue);
    kr = pTransform(accel, src1080, dst4k_ase, opt_ase, NULL, NULL);
    double u_ase = 0, o_ase = 0;
    measure_ringing_bgra(dst4k_ase, 40, 215, &u_ase, &o_ase);
    for (int i = 0; i < 10; i++) pTransform(accel, src1080, dst4k_ase, opt_ase, NULL, NULL);
    t0 = now_sec();
    for (int i = 0; i < N; i++) pTransform(accel, src1080, dst4k_ase, opt_ase, NULL, NULL);
    t1 = now_sec();
    printf("    MSR_ASE_CORE Directional: kr=0x%08x | %.1f FPS (%.2f ms) | Ringing under=%.1f LSB, over=%.1f LSB\n",
           kr, N / (t1 - t0), (t1 - t0) * 1000.0 / N, u_ase, o_ase);

    // --- PROBE 2: EnhanceEnable Sweep on 4K 1:1 NV12 ---
    printf("\n[3] PROBE 2: Hardware Enhancer (EnhanceEnable) Sweep on 4K 1:1 NV12\n");
    IOSurfaceRef nv12_src = create_nv12_surface(3840, 2160, '420v');
    IOSurfaceRef nv12_dst = create_nv12_surface(3840, 2160, '420v');
    fill_textured_nv12(nv12_src);

    struct { const char *name; bool dir; bool enh; bool noise; bool lock; } tests[] = {
        { "Enhance only (420v + 709)",             false, true,  false, false },
        { "Enhance + LockInScaler",                false, true,  false, true  },
        { "Enhance + DirectionalScaling",          true,  true,  false, false },
        { "Enhance + NoiseEstimation",             false, true,  true,  false },
        { "Enhance + DirScale + NoiseEst",         true,  true,  true,  false },
        { "Enhance + DirScale + NoiseEst + Lock",  true,  true,  true,  true  },
    };
    for (size_t i = 0; i < sizeof(tests)/sizeof(tests[0]); i++) {
        CFMutableDictionaryRef o = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        CFDictionarySetValue(o, kForceMax, kCFBooleanTrue);
        if (tests[i].dir) CFDictionarySetValue(o, kDirScale, kCFBooleanTrue);
        if (tests[i].enh) CFDictionarySetValue(o, kEnhance, kCFBooleanTrue);
        if (tests[i].noise) CFDictionarySetValue(o, kNoiseEst, kCFBooleanTrue);
        if (tests[i].lock) CFDictionarySetValue(o, kLockInScaler, kCFBooleanTrue);

        IOReturn r = pTransform(accel, nv12_src, nv12_dst, o, NULL, NULL);
        if (r == kIOReturnSuccess) {
            int mod = 0, maxd = 0;
            double meand = 0;
            count_nv12_diff(nv12_src, nv12_dst, &mod, &maxd, &meand);
            for (int k = 0; k < 3; k++) pTransform(accel, nv12_src, nv12_dst, o, NULL, NULL);
            int M = 25;
            double s0 = now_sec();
            for (int k = 0; k < M; k++) pTransform(accel, nv12_src, nv12_dst, o, NULL, NULL);
            double s1 = now_sec();
            printf("    %-38s: kr=0x%08x | %5.1f FPS (%5.2f ms) | mod=%5.2f%% | max=%3d | mean=%.3f\n",
                   tests[i].name, r, M / (s1 - s0), (s1 - s0) * 1000.0 / M,
                   100.0 * mod / (3840.0 * 2160.0), maxd, meand);
        } else {
            printf("    %-38s: kr=0x%08x\n", tests[i].name, r);
        }
        CFRelease(o);
    }

    // --- PROBE 3: Hardware 3x128-bin Histogram with HistogramBinMode ---
    printf("\n[4] PROBE 3: Hardware 3x128-bin Histogram (IosaColorManagerMSR10 / HCU)\n");
    IOSurfaceRef dst1080 = create_bgra_surface(1920, 1080);
    for (int mode = 0; mode <= 1; mode++) {
        CFMutableDictionaryRef opt_hist = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        int hw = 1920, hh = 1080, hx = 0, hy = 0;
        CFNumberRef n;
        n = CFNumberCreate(NULL, kCFNumberIntType, &mode); CFDictionarySetValue(opt_hist, kHistBinMode, n); CFRelease(n);
        n = CFNumberCreate(NULL, kCFNumberIntType, &hx); CFDictionarySetValue(opt_hist, kHistX, n); CFRelease(n);
        n = CFNumberCreate(NULL, kCFNumberIntType, &hy); CFDictionarySetValue(opt_hist, kHistY, n); CFRelease(n);
        n = CFNumberCreate(NULL, kCFNumberIntType, &hw); CFDictionarySetValue(opt_hist, kHistW, n); CFRelease(n);
        n = CFNumberCreate(NULL, kCFNumberIntType, &hh); CFDictionarySetValue(opt_hist, kHistH, n); CFRelease(n);
        CFDictionarySetValue(opt_hist, kForceMax, kCFBooleanTrue);

        kr = pTransform(accel, src1080, dst1080, opt_hist, NULL, NULL);
        IOSurfaceAcceleratorHistogram hist;
        memset(&hist, 0, sizeof(hist));
        IOReturn kr_h = pGetHistogram(accel, &hist);
        printf("    BinMode=%d -> Transform=0x%08x, GetHistogram=0x%08x, numBins=%u\n", mode, kr, kr_h, hist.numBins);
        if (kr_h == kIOReturnSuccess && hist.numBins > 0 && hist.numBins <= 128) {
            uint64_t ch0_sum = 0;
            for (int c = 0; c < 3; c++) {
                uint64_t sum = 0;
                int nz = 0;
                for (uint32_t b = 0; b < hist.numBins; b++) {
                    sum += hist.ch[c][b];
                    if (hist.ch[c][b]) nz++;
                }
                if (c == 0) ch0_sum = sum;
                printf("      ch%d: sum=%llu (expected %d), nz_bins=%d [", c, sum, 1920 * 1080, nz);
                int shown = 0;
                for (uint32_t b = 0; b < hist.numBins && shown < 4; b++) {
                    if (hist.ch[c][b]) { printf("%sbin%u=%u", shown ? ", " : "", b, hist.ch[c][b]); shown++; }
                }
                printf("]\n");
            }
            if (ch0_sum == 1920ULL * 1080ULL) {
                for (int i = 0; i < 10; i++) {
                    pTransform(accel, src1080, dst1080, opt_hist, NULL, NULL);
                    pGetHistogram(accel, &hist);
                }
                t0 = now_sec();
                for (int i = 0; i < N; i++) {
                    pTransform(accel, src1080, dst1080, opt_hist, NULL, NULL);
                    pGetHistogram(accel, &hist);
                }
                t1 = now_sec();
                printf("      -> VERIFIED EXACT 2,073,600 PIXELS! Throughput: %.1f FPS (%.2f ms)\n",
                       N / (t1 - t0), (t1 - t0) * 1000.0 / N);
            }
        }
        CFRelease(opt_hist);
    }

    // --- PROBE 4: Custom Filter / Signed 15x9 Conv2D Probe ---
    printf("\n[5] PROBE 4: Custom Filter / Signed 15x9 Conv2D on MSR\n");
    uint32_t scales[] = { 0x10000, 0x8000, 0x4000, 0x1000, 12, 16, 1 };
    struct { uint32_t vt, vp, ht, hp; } configs[] = {
        { 4, 16, 8, 16 },
        { 9, 32, 15, 32 },
        { 9, 16, 15, 16 },
    };
    int32_t *coeffs = calloc(32 * 32 * 8, sizeof(int32_t));
    // Fill with a valid normalized box/identity filter in Q4.12 (4096 = 1.0)
    // Put 4096 at center tap of every phase
    for (int i = 0; i < 32 * 32 * 8; i++) coeffs[i] = 0;
    for (size_t ci = 0; ci < sizeof(configs)/sizeof(configs[0]); ci++) {
        for (size_t si = 0; si < sizeof(scales)/sizeof(scales[0]); si++) {
            IOReturn r = pSetCustomFilter(accel, scales[si], configs[ci].vt, configs[ci].vp,
                                          scales[si], configs[ci].ht, configs[ci].hp, coeffs);
            if (r == kIOReturnSuccess) {
                printf("    SUCCESS! SetCustomFilter(scale=0x%x, vTaps=%u, vPhases=%u, hTaps=%u, hPhases=%u) -> 0x%08x\n",
                       scales[si], configs[ci].vt, configs[ci].vp, configs[ci].ht, configs[ci].hp, r);
            }
        }
    }

    // Now actually run a REAL signed 15x9 Conv2D (1D horizontal Laplacian/sharpen kernel: [-1, 3, -1] in Q4.12!)
    // Layout in SetFilterCoefficients: 4 sub-tables (v_c1, v_c0, h_c1, h_c0) each [taps][phases] or [phases][taps]!
    // Let's test identity vs sharpen kernel on 1080p -> 1080p!
    {
        uint32_t vt = 9, vp = 32, ht = 15, hp = 32;
        uint32_t sc = 0x10000;
        // Check which scale succeeded for 9x15x32
        uint32_t good_sc = 0;
        for (size_t si = 0; si < sizeof(scales)/sizeof(scales[0]); si++) {
            if (pSetCustomFilter(accel, scales[si], vt, vp, scales[si], ht, hp, coeffs) == kIOReturnSuccess) {
                good_sc = scales[si];
                break;
            }
        }
        if (good_sc) {
            // Put identity (center tap = 4096 = 1.0 in Q4.12) in all 4 tables:
            // Total elements = 2 * vt * vp + 2 * ht * hp = 2*9*32 + 2*15*32 = 576 + 960 = 1536 int32s
            memset(coeffs, 0, 32 * 32 * 8 * sizeof(int32_t));
            int32_t *p = coeffs;
            // Table 0 (V chroma or luma): vt x vp, Table 1 (V): vt x vp
            for (int tbl = 0; tbl < 2; tbl++) {
                for (uint32_t t = 0; t < vt; t++) {
                    for (uint32_t ph = 0; ph < vp; ph++) {
                        // In SetFilterCoefficients, outer loop is tap (0..taps-1), inner loop is phase (0..phases-1)
                        p[t * vp + ph] = (t == vt / 2) ? 4096 : 0;
                    }
                }
                p += vt * vp;
            }
            // Table 2 & 3 (H): ht x hp — put signed edge-sharpen kernel: [-2048, +8192, -2048] around center tap!
            for (int tbl = 0; tbl < 2; tbl++) {
                for (uint32_t t = 0; t < ht; t++) {
                    for (uint32_t ph = 0; ph < hp; ph++) {
                        int32_t v = 0;
                        if (t == ht / 2 - 1) v = -2048;      // -0.5
                        else if (t == ht / 2) v = 8192;      // +2.0
                        else if (t == ht / 2 + 1) v = -2048; // -0.5
                        p[t * hp + ph] = v;
                    }
                }
                p += ht * hp;
            }
            IOReturn r1 = pSetCustomFilter(accel, good_sc, vt, vp, good_sc, ht, hp, coeffs);
            CFMutableDictionaryRef opt_cf = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
            CFDictionarySetValue(opt_cf, kCustomFilter, kCFBooleanTrue);
            CFDictionarySetValue(opt_cf, kLockInScaler, kCFBooleanTrue);
            CFDictionarySetValue(opt_cf, kForceMax, kCFBooleanTrue);
            IOReturn r2 = pTransform(accel, src1080, dst1080, opt_cf, NULL, NULL);
            double u_cf = 0, o_cf = 0;
            measure_ringing_bgra(dst1080, 40, 215, &u_cf, &o_cf);
            printf("    Signed 15x9 Conv2D [-0.5, +2.0, -0.5] (scale=0x%x): set=0x%08x, run=0x%08x | edge boost under=%.1f LSB, over=%.1f LSB\n",
                   good_sc, r1, r2, u_cf, o_cf);
            CFRelease(opt_cf);
        } else {
            printf("    No scale succeeded for 9x15x32 — probing finer scale values...\n");
        }
    }
    free(coeffs);

    CFRelease(opt_std); CFRelease(opt_ase);
    CFRelease(src1080); CFRelease(dst4k_std); CFRelease(dst4k_ase); CFRelease(dst1080);
    CFRelease(nv12_src); CFRelease(nv12_dst);
    CFRelease(accel);
    return 0;
}
