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
typedef IOReturn (*fn_Transform)(IOSurfaceAcceleratorRef, IOSurfaceRef, IOSurfaceRef, CFDictionaryRef, void *, void *);
typedef IOReturn (*fn_SetCustomFilter)(IOSurfaceAcceleratorRef, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, const void *);

// IOReport dynamic prototypes (libIOReport.dylib - unprivileged!)
typedef CFDictionaryRef (*fn_IOReportCopyChannelsInGroup)(CFStringRef, CFStringRef, uint64_t, uint64_t, uint64_t);
typedef void (*fn_IOReportMergeChannels)(CFDictionaryRef, CFDictionaryRef, CFTypeRef);
typedef CFTypeRef (*fn_IOReportCreateSubscription)(void *, CFMutableDictionaryRef, CFMutableDictionaryRef *, uint64_t, CFTypeRef);
typedef CFDictionaryRef (*fn_IOReportCreateSamples)(CFTypeRef, CFMutableDictionaryRef, CFTypeRef);
typedef CFDictionaryRef (*fn_IOReportCreateSamplesDelta)(CFDictionaryRef, CFDictionaryRef, CFTypeRef);
typedef int (*fn_IOReportIterate)(CFDictionaryRef, int (^)(CFDictionaryRef));
typedef CFStringRef (*fn_IOReportChannelGetChannelName)(CFDictionaryRef);
typedef CFStringRef (*fn_IOReportChannelGetGroup)(CFDictionaryRef);
typedef CFStringRef (*fn_IOReportChannelGetSubGroup)(CFDictionaryRef);
typedef CFStringRef (*fn_IOReportChannelGetUnitLabel)(CFDictionaryRef);
typedef int64_t (*fn_IOReportSimpleGetIntegerValue)(CFDictionaryRef, int32_t);
typedef int (*fn_IOReportChannelGetFormat)(CFDictionaryRef);

static double now_sec(void) {
    static mach_timebase_info_data_t tb = {0};
    if (tb.denom == 0) mach_timebase_info(&tb);
    return (double)mach_absolute_time() * (double)tb.numer / (double)tb.denom / 1e9;
}

static IOSurfaceRef create_surface(int w, int h, uint32_t pixfmt, int bpe, bool compressed) {
    int bpr = ((w * bpe + 63) / 64) * 64;
    int alloc_size = bpr * h;
    CFMutableDictionaryRef d = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFNumberRef n;
    n = CFNumberCreate(NULL, kCFNumberIntType, &w); CFDictionarySetValue(d, kIOSurfaceWidth, n); CFRelease(n);
    n = CFNumberCreate(NULL, kCFNumberIntType, &h); CFDictionarySetValue(d, kIOSurfaceHeight, n); CFRelease(n);
    n = CFNumberCreate(NULL, kCFNumberIntType, &bpe); CFDictionarySetValue(d, kIOSurfaceBytesPerElement, n); CFRelease(n);
    if (!compressed) {
        n = CFNumberCreate(NULL, kCFNumberIntType, &bpr); CFDictionarySetValue(d, kIOSurfaceBytesPerRow, n); CFRelease(n);
        n = CFNumberCreate(NULL, kCFNumberIntType, &alloc_size); CFDictionarySetValue(d, kIOSurfaceAllocSize, n); CFRelease(n);
    } else {
        int ctype = 2; // IOSurfaceCompressionType = 2 (Interchange / lossless)
        n = CFNumberCreate(NULL, kCFNumberIntType, &ctype);
        CFDictionarySetValue(d, CFSTR("IOSurfaceCompressionType"), n);
        CFRelease(n);
    }
    n = CFNumberCreate(NULL, kCFNumberSInt32Type, &pixfmt); CFDictionarySetValue(d, kIOSurfacePixelFormat, n); CFRelease(n);
    IOSurfaceRef s = IOSurfaceCreate(d);
    CFRelease(d);
    return s;
}

static uint16_t float_to_fp16(float f) {
    _Float16 h = (_Float16)f;
    uint16_t u;
    memcpy(&u, &h, 2);
    return u;
}

static float fp16_to_float(uint16_t u) {
    _Float16 h;
    memcpy(&h, &u, 2);
    return (float)h;
}

int main(void) {
    void *h = dlopen("/System/Library/PrivateFrameworks/IOSurfaceAccelerator.framework/IOSurfaceAccelerator", RTLD_NOW);
    fn_Create pCreate = (fn_Create)dlsym(h, "IOSurfaceAcceleratorCreate");
    fn_Transform pTransform = (fn_Transform)dlsym(h, "IOSurfaceAcceleratorTransformSurface");
    fn_SetCustomFilter pSetCustomFilter = (fn_SetCustomFilter)dlsym(h, "IOSurfaceAcceleratorSetCustomFilter");

    CFStringRef kDirScale = *(CFStringRef *)dlsym(h, "kIOSurfaceAcceleratorDirectionalScalingEnable");
    CFStringRef kForceMax = *(CFStringRef *)dlsym(h, "kIOSurfaceAcceleratorForceMaxSpeedKey");
    CFStringRef kCustomFilter = *(CFStringRef *)dlsym(h, "kIOSurfaceAcceleratorUseCustomFilter");
    CFStringRef kLockInScaler = *(CFStringRef *)dlsym(h, "kIOSurfaceAcceleratorLockInScaler");
    CFStringRef kTransform = *(CFStringRef *)dlsym(h, "kIOSurfaceAcceleratorSymmetricTransformKey");
    CFStringRef kFilmGrain = *(CFStringRef *)dlsym(h, "kIOSurfaceAcceleratorFilmGrainEnable");
    CFStringRef kHDR = *(CFStringRef *)dlsym(h, "kIOSurfaceAcceleratorHDREnable");

    IOSurfaceAcceleratorRef accel = NULL;
    if (pCreate(NULL, NULL, &accel) != 0) { printf("Create failed\n"); return 1; }

    // === 1. TEST IOReport LIVE MSR POWER MEASUREMENT ===
    printf("=== [1] IOReport Unprivileged Power Probe ===\n");
    void *ior = dlopen("/usr/lib/libIOReport.dylib", RTLD_NOW);
    if (ior) {
        fn_IOReportCopyChannelsInGroup copyCh = dlsym(ior, "IOReportCopyChannelsInGroup");
        fn_IOReportCreateSubscription createSub = dlsym(ior, "IOReportCreateSubscription");
        fn_IOReportCreateSamples createSamples = dlsym(ior, "IOReportCreateSamples");
        fn_IOReportCreateSamplesDelta createDelta = dlsym(ior, "IOReportCreateSamplesDelta");
        fn_IOReportIterate iterate = dlsym(ior, "IOReportIterate");
        fn_IOReportChannelGetChannelName getName = dlsym(ior, "IOReportChannelGetChannelName");
        fn_IOReportChannelGetUnitLabel getUnit = dlsym(ior, "IOReportChannelGetUnitLabel");
        fn_IOReportSimpleGetIntegerValue getInt = dlsym(ior, "IOReportSimpleGetIntegerValue");

        CFDictionaryRef ch = copyCh(CFSTR("Energy Model"), NULL, 0, 0, 0);
        if (ch) {
            CFMutableDictionaryRef mch = CFDictionaryCreateMutableCopy(NULL, 0, ch);
            CFMutableDictionaryRef sub_ch = NULL;
            CFTypeRef sub = createSub(NULL, mch, &sub_ch, 0, NULL);
            if (sub && sub_ch) {
                IOSurfaceRef s1080 = create_surface(1920, 1080, 'BGRA', 4, false);
                IOSurfaceRef d4k = create_surface(3840, 2160, 'BGRA', 4, false);
                CFMutableDictionaryRef opt_std = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
                CFDictionarySetValue(opt_std, kForceMax, kCFBooleanTrue);
                CFMutableDictionaryRef opt_ase = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
                CFDictionarySetValue(opt_ase, kForceMax, kCFBooleanTrue);
                CFDictionarySetValue(opt_ase, kDirScale, kCFBooleanTrue);

                // Measure Standard vs ASE power over 200 frames each!
                for (int pass = 0; pass < 2; pass++) {
                    CFDictionaryRef opt = (pass == 0) ? opt_std : opt_ase;
                    for (int i = 0; i < 10; i++) pTransform(accel, s1080, d4k, opt, NULL, NULL);
                    CFDictionaryRef samp0 = createSamples(sub, sub_ch, NULL);
                    double t0 = now_sec();
                    int N = 200;
                    for (int i = 0; i < N; i++) pTransform(accel, s1080, d4k, opt, NULL, NULL);
                    double dt = now_sec() - t0;
                    CFDictionaryRef samp1 = createSamples(sub, sub_ch, NULL);
                    CFDictionaryRef delta = createDelta(samp0, samp1, NULL);

                    printf("  Pass %s (%.1f FPS over %.2fs):\n", pass == 0 ? "POLYPHASE_SINC" : "MSR_ASE_CORE  ", N / dt, dt);
                    iterate(delta, ^int(CFDictionaryRef item) {
                        CFStringRef nm = getName(item);
                        if (!nm) return 0;
                        char nbuf[128] = {0}, ubuf[32] = {0};
                        CFStringGetCString(nm, nbuf, sizeof(nbuf), kCFStringEncodingUTF8);
                        CFStringRef un = getUnit(item);
                        if (un) CFStringGetCString(un, ubuf, sizeof(ubuf), kCFStringEncodingUTF8);
                        if (strstr(nbuf, "MSR") || strstr(nbuf, "GPU") || strstr(nbuf, "ANE") || strstr(nbuf, "DRAM") || strstr(nbuf, "DCP")) {
                            int64_t val = getInt(item, 0);
                            double watts = 0;
                            if (strcmp(ubuf, "nJ") == 0) watts = val / 1e9 / dt;
                            else if (strcmp(ubuf, "uJ") == 0) watts = val / 1e6 / dt;
                            else if (strcmp(ubuf, "mJ") == 0) watts = val / 1e3 / dt;
                            if (watts > 0.0005 || strstr(nbuf, "MSR") || strstr(nbuf, "GPU"))
                                printf("    %-20s : %8lld %-4s -> %.4f W\n", nbuf, val, ubuf, watts);
                        }
                        return 0;
                    });
                    CFRelease(delta); CFRelease(samp1); CFRelease(samp0);
                }
                CFRelease(opt_std); CFRelease(opt_ase); CFRelease(s1080); CFRelease(d4k);
            }
            if (sub) CFRelease(sub);
            if (sub_ch) CFRelease(sub_ch);
            CFRelease(mch); CFRelease(ch);
        } else {
            printf("  IOReportCopyChannelsInGroup returned NULL\n");
        }
    }

    // === 2. TEST FP16 ('RGhA') & HARDWARE LOSSLESS COMPRESSION ===
    printf("\n=== [2] FP16 ('RGhA') & Lossless Compression Probe ===\n");
    IOSurfaceRef fp16_src = create_surface(1920, 1080, 'RGhA', 8, false);
    IOSurfaceRef fp16_dst = create_surface(3840, 2160, 'RGhA', 8, false);
    printf("  FP16 surfaces created: src=%p, dst=%p\n", fp16_src, fp16_dst);
    if (fp16_src && fp16_dst) {
        // Fill with negative & positive FP16 values!
        IOSurfaceLock(fp16_src, 0, NULL);
        int bpr = (int)IOSurfaceGetBytesPerRow(fp16_src);
        uint8_t *base = (uint8_t *)IOSurfaceGetBaseAddress(fp16_src);
        for (int y = 0; y < 1080; y++) {
            uint16_t *row = (uint16_t *)(base + y * bpr);
            for (int x = 0; x < 1920; x++) {
                float v = (x < 960) ? -0.5f : 1.5f;
                uint16_t h16 = float_to_fp16(v);
                row[x*4+0] = h16; row[x*4+1] = h16; row[x*4+2] = h16; row[x*4+3] = float_to_fp16(1.0f);
            }
        }
        IOSurfaceUnlock(fp16_src, 0, NULL);

        CFMutableDictionaryRef opt_ase = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        CFDictionarySetValue(opt_ase, kDirScale, kCFBooleanTrue);
        CFDictionarySetValue(opt_ase, kForceMax, kCFBooleanTrue);
        IOReturn r = pTransform(accel, fp16_src, fp16_dst, opt_ase, NULL, NULL);
        double t0 = now_sec();
        int N = 60;
        for (int i = 0; i < N; i++) pTransform(accel, fp16_src, fp16_dst, opt_ase, NULL, NULL);
        double dt = now_sec() - t0;
        IOSurfaceLock(fp16_dst, kIOSurfaceLockReadOnly, NULL);
        uint16_t *drow = (uint16_t *)((uint8_t *)IOSurfaceGetBaseAddress(fp16_dst) + 500 * IOSurfaceGetBytesPerRow(fp16_dst));
        float left_v = fp16_to_float(drow[100*4+0]);
        float right_v = fp16_to_float(drow[3000*4+0]);
        IOSurfaceUnlock(fp16_dst, kIOSurfaceLockReadOnly, NULL);
        printf("  FP16 1080p->4K MSR_ASE_CORE: kr=0x%08x | %.1f FPS | left=%.3f (in -0.500), right=%.3f (in 1.500)\n",
               r, N / dt, left_v, right_v);
        CFRelease(opt_ase);
        CFRelease(fp16_src); CFRelease(fp16_dst);
    }

    // === 3. TEST 2D IMPULSE RESPONSE OF 15x9 SIGNED CONV2D ON FP16 ===
    printf("\n=== [3] Exact 15x9 Signed Separable Conv2D Impulse Response (FP16 1:1) ===\n");
    IOSurfaceRef c_src = create_surface(256, 256, 'RGhA', 8, false);
    IOSurfaceRef c_dst = create_surface(256, 256, 'RGhA', 8, false);
    if (c_src && c_dst) {
        IOSurfaceLock(c_src, 0, NULL);
        memset(IOSurfaceGetBaseAddress(c_src), 0, IOSurfaceGetAllocSize(c_src));
        // Put a single unit impulse (1.0) at (128, 128)!
        uint16_t *imp = (uint16_t *)((uint8_t *)IOSurfaceGetBaseAddress(c_src) + 128 * IOSurfaceGetBytesPerRow(c_src)) + 128 * 4;
        imp[0] = imp[1] = imp[2] = imp[3] = float_to_fp16(1.0f);
        IOSurfaceUnlock(c_src, 0, NULL);

        // Set 9-tap vertical kernel: [0, 0, 0, -0.25, +1.0, +0.5, 0, 0, 0]
        // Set 15-tap horizontal kernel: [0,0,0,0,0, -0.5, +0.25, +1.0, +0.75, -0.125, 0,0,0,0,0]
        int32_t *coeffs = calloc(32 * 32 * 8, sizeof(int32_t));
        float vk[9]  = { 0, 0, 0, -0.25f, 1.0f, 0.5f, 0, 0, 0 };
        float hk[15] = { 0, 0, 0, 0, 0, -0.5f, 0.25f, 1.0f, 0.75f, -0.125f, 0, 0, 0, 0, 0 };
        int32_t *p = coeffs;
        for (int tbl = 0; tbl < 2; tbl++) {
            for (int t = 0; t < 9; t++)
                for (int ph = 0; ph < 32; ph++)
                    p[t * 32 + ph] = (int32_t)lroundf(vk[t] * 4096.0f);
            p += 9 * 32;
        }
        for (int tbl = 0; tbl < 2; tbl++) {
            for (int t = 0; t < 15; t++)
                for (int ph = 0; ph < 32; ph++)
                    p[t * 32 + ph] = (int32_t)lroundf(hk[t] * 4096.0f);
            p += 15 * 32;
        }
        IOReturn r1 = pSetCustomFilter(accel, 0x10000, 9, 32, 0x10000, 15, 32, coeffs);
        CFMutableDictionaryRef opt_cf = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        CFDictionarySetValue(opt_cf, kCustomFilter, kCFBooleanTrue);
        CFDictionarySetValue(opt_cf, kLockInScaler, kCFBooleanTrue);
        IOReturn r2 = pTransform(accel, c_src, c_dst, opt_cf, NULL, NULL);
        printf("  SetCustomFilter=0x%08x, Transform=0x%08x\n", r1, r2);
        IOSurfaceLock(c_dst, kIOSurfaceLockReadOnly, NULL);
        int dbpr = (int)IOSurfaceGetBytesPerRow(c_dst);
        uint8_t *dbase = (uint8_t *)IOSurfaceGetBaseAddress(c_dst);
        printf("  2D Impulse Response around (128,128) [rows dy=-2..+2, cols dx=-3..+3]:\n");
        for (int dy = -2; dy <= 2; dy++) {
            printf("    dy=%+d: ", dy);
            uint16_t *row = (uint16_t *)(dbase + (128 + dy) * dbpr);
            for (int dx = -3; dx <= 3; dx++) {
                printf("%+7.3f ", fp16_to_float(row[(128 + dx) * 4 + 0]));
            }
            printf("\n");
        }
        IOSurfaceUnlock(c_dst, kIOSurfaceLockReadOnly, NULL);
        free(coeffs); CFRelease(opt_cf); CFRelease(c_src); CFRelease(c_dst);
    }

    // === 4. TEST HARDWARE ROTATION / FLIP ===
    printf("\n=== [4] Hardware Symmetric Transform (Rotation / Mirror) ===\n");
    IOSurfaceRef r_src = create_surface(1920, 1080, 'BGRA', 4, false);
    IOSurfaceRef r_dst_rot = create_surface(1080, 1920, 'BGRA', 4, false);
    IOSurfaceRef r_dst_same = create_surface(1920, 1080, 'BGRA', 4, false);
    for (int tf = 1; tf <= 7; tf++) {
        CFMutableDictionaryRef o = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        CFNumberRef n = CFNumberCreate(NULL, kCFNumberIntType, &tf);
        CFDictionarySetValue(o, kTransform, n); CFRelease(n);
        IOSurfaceRef dst = (tf >= 4) ? r_dst_rot : r_dst_same;
        IOReturn r = pTransform(accel, r_src, dst, o, NULL, NULL);
        printf("  Transform=%d -> kr=0x%08x\n", tf, r);
        CFRelease(o);
    }
    CFRelease(r_src); CFRelease(r_dst_rot); CFRelease(r_dst_same);

    // === 5. TEST FilmGrain & HDR flags ===
    printf("\n=== [5] FilmGrain & HDR Flags ===\n");
    IOSurfaceRef fg_s = create_surface(1920, 1080, 'BGRA', 4, false);
    IOSurfaceRef fg_d = create_surface(1920, 1080, 'BGRA', 4, false);
    {
        CFMutableDictionaryRef o = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        CFDictionarySetValue(o, kFilmGrain, kCFBooleanTrue);
        printf("  FilmGrainEnable (BGRA) -> kr=0x%08x\n", pTransform(accel, fg_s, fg_d, o, NULL, NULL));
        CFRelease(o);
    }
    {
        CFMutableDictionaryRef o = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        CFDictionarySetValue(o, kHDR, kCFBooleanTrue);
        printf("  HDREnable (BGRA)       -> kr=0x%08x\n", pTransform(accel, fg_s, fg_d, o, NULL, NULL));
        CFRelease(o);
    }
    CFRelease(fg_s); CFRelease(fg_d);
    CFRelease(accel);
    return 0;
}
