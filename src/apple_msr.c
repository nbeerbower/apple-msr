#include "apple_msr.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <dlfcn.h>
#include <mach/mach_time.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>

typedef void *IOSurfaceAcceleratorRef;

typedef IOReturn (*fn_IOSACreate)(CFAllocatorRef, CFDictionaryRef, IOSurfaceAcceleratorRef *);
typedef IOReturn (*fn_IOSATransform)(IOSurfaceAcceleratorRef, IOSurfaceRef, IOSurfaceRef, CFDictionaryRef, void *, void *);
typedef IOReturn (*fn_IOSAGetHistogram)(IOSurfaceAcceleratorRef, void *);
typedef io_service_t (*fn_IOSAGetService)(IOSurfaceAcceleratorRef);
typedef IOReturn (*fn_IOSASetCustomFilter)(IOSurfaceAcceleratorRef, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, const void *);

// Exact userspace ABI layout for IOSurfaceAcceleratorGetHistogram
typedef struct {
    uint32_t numBins;
    uint32_t data[3 * 128];
    uint32_t pad;
    uint32_t *ch[3];
} iosa_histogram_raw_t;

struct msr_ctx {
    void *dl_handle;
    IOSurfaceAcceleratorRef accel;
    msr_caps_t caps;

    fn_IOSACreate pCreate;
    fn_IOSATransform pTransform;
    fn_IOSAGetHistogram pGetHistogram;
    fn_IOSAGetService pGetService;
    fn_IOSASetCustomFilter pSetCustomFilter;

    CFStringRef kDirectionalScaling;
    CFStringRef kEnhance;
    CFStringRef kNoiseEstimation;
    CFStringRef kHDR;
    CFStringRef kForceMaxSpeed;
    CFStringRef kLockInScaler;
    CFStringRef kUseCustomFilter;
    CFStringRef kUseNearestFilter;
    CFStringRef kSymmetricTransform;
    CFStringRef kHistBinMode;
    CFStringRef kHistOffsetX;
    CFStringRef kHistOffsetY;
    CFStringRef kHistWidth;
    CFStringRef kHistHeight;

    // Reusable scratch buffers for histogram / BGRA->NV12->BGRA enhance
    IOSurfaceRef scratch_hist;
    int scratch_hist_w;
    int scratch_hist_h;
    uint32_t scratch_hist_fmt;

    IOSurfaceRef scratch_nv12_a;
    IOSurfaceRef scratch_nv12_b;
    int scratch_nv12_w;
    int scratch_nv12_h;
};

static double monotonic_sec(void) {
    static mach_timebase_info_data_t tb = {0};
    if (tb.denom == 0) mach_timebase_info(&tb);
    return (double)mach_absolute_time() * (double)tb.numer / (double)tb.denom / 1e9;
}

static int dict_get_int(CFDictionaryRef dict, CFStringRef key, int defval) {
    if (!dict) return defval;
    CFTypeRef v = CFDictionaryGetValue(dict, key);
    if (!v || CFGetTypeID(v) != CFNumberGetTypeID()) return defval;
    int out = defval;
    CFNumberGetValue((CFNumberRef)v, kCFNumberIntType, &out);
    return out;
}

static void load_caps(msr_ctx_t *ctx) {
    memset(&ctx->caps, 0, sizeof(ctx->caps));
    // Sensible defaults if IORegistry property lookup is restricted
    ctx->caps.h_taps = 15;
    ctx->caps.v_taps = 9;
    ctx->caps.h_phases = 32;
    ctx->caps.v_phases = 32;
    ctx->caps.coeff_pre_bits = 4;
    ctx->caps.coeff_post_bits = 12;
    ctx->caps.histogram_bins = 128;

    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("AppleM2ScalerCSCDriver"));
    bool release_svc = (svc != 0);
    if (!svc && ctx->pGetService) {
        svc = ctx->pGetService(ctx->accel);
    }
    if (!svc) return;

    CFMutableDictionaryRef props = NULL;
    if (IORegistryEntryCreateCFProperties(svc, &props, kCFAllocatorDefault, 0) != kIOReturnSuccess || !props) {
        if (release_svc) IOObjectRelease(svc);
        return;
    }
    if (release_svc) IOObjectRelease(svc);

    CFDictionaryRef cap = (CFDictionaryRef)CFDictionaryGetValue(props, CFSTR("IOSurfaceAcceleratorCapabilitiesDict"));
    if (cap && CFGetTypeID(cap) == CFDictionaryGetTypeID()) {
        ctx->caps.ase_api_version = dict_get_int(cap, CFSTR("IOSurfaceAcceleratorASEApiVersion"), 0);
        ctx->caps.hcu_api_version = dict_get_int(cap, CFSTR("IOSurfaceAcceleratorHCUApiVersion"), 0);
        ctx->caps.hdr_api_version = dict_get_int(cap, CFSTR("IOSurfaceAcceleratorHDRApiVersion"), 0);
        ctx->caps.h_taps = dict_get_int(cap, CFSTR("IOSurfaceAcceleratorFilterHorizontalTapsCount"), 15);
        ctx->caps.v_taps = dict_get_int(cap, CFSTR("IOSurfaceAcceleratorFilterVerticalTapsCount"), 9);
        ctx->caps.h_phases = dict_get_int(cap, CFSTR("IOSurfaceAcceleratorFilterHorizontalPhasesCount"), 32);
        ctx->caps.v_phases = dict_get_int(cap, CFSTR("IOSurfaceAcceleratorFilterVerticalPhasesCount"), 32);
        ctx->caps.coeff_pre_bits = dict_get_int(cap, CFSTR("IOSurfaceAcceleratorFilterCoefficientsPrePointBits"), 4);
        ctx->caps.coeff_post_bits = dict_get_int(cap, CFSTR("IOSurfaceAcceleratorFilterCoefficientsPostPointBits"), 12);
        ctx->caps.histogram_bins = dict_get_int(cap, CFSTR("kSurfaceAcceleratorCapabilitiesHistogramValues"), 128);
        ctx->caps.max_src_width = dict_get_int(cap, CFSTR("IOSurfaceAcceleratorCapabilitiesMaxSourceWidth"), 65536);
        ctx->caps.max_src_height = dict_get_int(cap, CFSTR("IOSurfaceAcceleratorCapabilitiesMaxSourceHeight"), 65536);
        ctx->caps.max_h_upscale = dict_get_int(cap, CFSTR("IOSurfaceAcceleratorCapabilitiesMaxHUpscale"), 8);
        ctx->caps.max_v_upscale = dict_get_int(cap, CFSTR("IOSurfaceAcceleratorCapabilitiesMaxVUpscale"), 8);

        ctx->caps.has_directional_scaling = dict_get_int(cap, CFSTR("IOSurfaceAcceleratorCapabilitiesDirectionalScaling"), 0) != 0;
        ctx->caps.has_enhancement = dict_get_int(cap, CFSTR("IOSurfaceAcceleratorCapabilitiesEnhancement"), 0) != 0;
        ctx->caps.has_histogram = dict_get_int(cap, CFSTR("kSurfaceAcceleratorCapabilitiesHistogram"), 0) != 0;
        ctx->caps.has_hdr = dict_get_int(cap, CFSTR("IOSurfaceAcceleratorCapabilitiesHDR"), 0) != 0;
        ctx->caps.has_film_grain = dict_get_int(cap, CFSTR("IOSurfaceAcceleratorCapabilitiesFilmGrain"), 0) != 0;
        ctx->caps.has_fp16 = dict_get_int(cap, CFSTR("IOSurfaceAcceleratorFormatInARGBV16"), 0) != 0;
        ctx->caps.has_compression = dict_get_int(cap, CFSTR("IOSurfaceAcceleratorCapabilitiesInterchangeCompression"), 0) != 0;
        ctx->caps.has_rotation = dict_get_int(cap, CFSTR("IOSurfaceAcceleratorCapabilitiesRotation"), 0) != 0;
    }

    CFRelease(props);
}

static CFStringRef load_cfstr_sym(void *h, const char *sym, CFStringRef fallback) {
    void *p = dlsym(h, sym);
    return p ? *(CFStringRef *)p : fallback;
}

msr_ctx_t *msr_open(void) {
    void *h = dlopen("/System/Library/PrivateFrameworks/IOSurfaceAccelerator.framework/IOSurfaceAccelerator", RTLD_NOW);
    if (!h) return NULL;

    msr_ctx_t *ctx = calloc(1, sizeof(msr_ctx_t));
    if (!ctx) {
        dlclose(h);
        return NULL;
    }
    ctx->dl_handle = h;
    ctx->pCreate = (fn_IOSACreate)dlsym(h, "IOSurfaceAcceleratorCreate");
    ctx->pTransform = (fn_IOSATransform)dlsym(h, "IOSurfaceAcceleratorTransformSurface");
    ctx->pGetHistogram = (fn_IOSAGetHistogram)dlsym(h, "IOSurfaceAcceleratorGetHistogram");
    ctx->pGetService = (fn_IOSAGetService)dlsym(h, "IOSurfaceAcceleratorGetServiceObject");
    ctx->pSetCustomFilter = (fn_IOSASetCustomFilter)dlsym(h, "IOSurfaceAcceleratorSetCustomFilter");

    if (!ctx->pCreate || !ctx->pTransform) {
        free(ctx);
        dlclose(h);
        return NULL;
    }

    ctx->kDirectionalScaling = load_cfstr_sym(h, "kIOSurfaceAcceleratorDirectionalScalingEnable", CFSTR("DirectionalScalingEnable"));
    ctx->kEnhance            = load_cfstr_sym(h, "kIOSurfaceAcceleratorEnhanceEnable", CFSTR("EnhanceEnable"));
    ctx->kNoiseEstimation    = load_cfstr_sym(h, "kIOSurfaceAcceleratorNoiseEstimationEnable", CFSTR("NoiseEstimationEnable"));
    ctx->kHDR                = load_cfstr_sym(h, "kIOSurfaceAcceleratorHDREnable", CFSTR("HDREnable"));
    ctx->kForceMaxSpeed      = load_cfstr_sym(h, "kIOSurfaceAcceleratorForceMaxSpeedKey", CFSTR("ForceMaxSpeed"));
    ctx->kLockInScaler       = load_cfstr_sym(h, "kIOSurfaceAcceleratorLockInScaler", CFSTR("LockInScaler"));
    ctx->kUseCustomFilter    = load_cfstr_sym(h, "kIOSurfaceAcceleratorUseCustomFilter", CFSTR("CustomFilter"));
    ctx->kUseNearestFilter   = load_cfstr_sym(h, "kIOSurfaceAcceleratorUseNearestFilter", CFSTR("NearestFilter"));
    ctx->kSymmetricTransform = load_cfstr_sym(h, "kIOSurfaceAcceleratorSymmetricTransformKey", CFSTR("Transform"));
    ctx->kHistBinMode        = load_cfstr_sym(h, "kIOSurfaceAcceleratorHistogramBinMode", CFSTR("HistogramBinMode"));
    ctx->kHistOffsetX        = load_cfstr_sym(h, "kIOSurfaceAcceleratorHistogramOffsetX", CFSTR("HistogramOffsetX"));
    ctx->kHistOffsetY        = load_cfstr_sym(h, "kIOSurfaceAcceleratorHistogramOffsetY", CFSTR("HistogramOffsetY"));
    ctx->kHistWidth          = load_cfstr_sym(h, "kIOSurfaceAcceleratorHistogramWidth", CFSTR("HistogramWidth"));
    ctx->kHistHeight         = load_cfstr_sym(h, "kIOSurfaceAcceleratorHistogramHeight", CFSTR("HistogramHeight"));

    IOReturn kr = ctx->pCreate(kCFAllocatorDefault, NULL, &ctx->accel);
    if (kr != kIOReturnSuccess || !ctx->accel) {
        free(ctx);
        dlclose(h);
        return NULL;
    }

    load_caps(ctx);
    return ctx;
}

void msr_close(msr_ctx_t *ctx) {
    if (!ctx) return;
    if (ctx->scratch_hist) CFRelease(ctx->scratch_hist);
    if (ctx->scratch_nv12_a) CFRelease(ctx->scratch_nv12_a);
    if (ctx->scratch_nv12_b) CFRelease(ctx->scratch_nv12_b);
    if (ctx->accel) CFRelease(ctx->accel);
    if (ctx->dl_handle) dlclose(ctx->dl_handle);
    free(ctx);
}

const msr_caps_t *msr_get_caps(const msr_ctx_t *ctx) {
    return ctx ? &ctx->caps : NULL;
}

// --- Surface Creation Helpers ---

static IOSurfaceRef create_packed_surface(int width, int height, uint32_t pixfmt, int bpe) {
    if (width <= 0 || height <= 0) return NULL;
    int bpr = ((width * bpe + 63) / 64) * 64;
    int alloc_size = bpr * height;

    CFMutableDictionaryRef d = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFNumberRef n;
    n = CFNumberCreate(NULL, kCFNumberIntType, &width); CFDictionarySetValue(d, kIOSurfaceWidth, n); CFRelease(n);
    n = CFNumberCreate(NULL, kCFNumberIntType, &height); CFDictionarySetValue(d, kIOSurfaceHeight, n); CFRelease(n);
    n = CFNumberCreate(NULL, kCFNumberIntType, &bpe); CFDictionarySetValue(d, kIOSurfaceBytesPerElement, n); CFRelease(n);
    n = CFNumberCreate(NULL, kCFNumberIntType, &bpr); CFDictionarySetValue(d, kIOSurfaceBytesPerRow, n); CFRelease(n);
    n = CFNumberCreate(NULL, kCFNumberIntType, &alloc_size); CFDictionarySetValue(d, kIOSurfaceAllocSize, n); CFRelease(n);
    n = CFNumberCreate(NULL, kCFNumberSInt32Type, &pixfmt); CFDictionarySetValue(d, kIOSurfacePixelFormat, n); CFRelease(n);

    IOSurfaceRef s = IOSurfaceCreate(d);
    CFRelease(d);
    return s;
}

IOSurfaceRef msr_surface_create_bgra(int width, int height) {
    return create_packed_surface(width, height, 'BGRA', 4);
}

IOSurfaceRef msr_surface_create_fp16(int width, int height) {
    return create_packed_surface(width, height, 'RGhA', 8);
}

IOSurfaceRef msr_surface_create_nv12(int width, int height, bool full_range) {
    if (width <= 0 || height <= 0 || (width & 1) || (height & 1)) return NULL;
    uint32_t pixfmt = full_range ? '420f' : '420v';
    int y_bpr = ((width + 63) / 64) * 64;
    int y_size = y_bpr * height;
    int uv_w = width / 2, uv_h = height / 2;
    int uv_bpe = 2;
    int uv_bpr = ((uv_w * uv_bpe + 63) / 64) * 64;
    int uv_size = uv_bpr * uv_h;
    int uv_off = ((y_size + 63) / 64) * 64;
    int total_size = uv_off + uv_size;
    int y_bpe = 1, y_off = 0;

    CFMutableDictionaryRef p0 = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFNumberRef n;
    n = CFNumberCreate(NULL, kCFNumberIntType, &width); CFDictionarySetValue(p0, kIOSurfacePlaneWidth, n); CFRelease(n);
    n = CFNumberCreate(NULL, kCFNumberIntType, &height); CFDictionarySetValue(p0, kIOSurfacePlaneHeight, n); CFRelease(n);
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
    n = CFNumberCreate(NULL, kCFNumberIntType, &width); CFDictionarySetValue(d, kIOSurfaceWidth, n); CFRelease(n);
    n = CFNumberCreate(NULL, kCFNumberIntType, &height); CFDictionarySetValue(d, kIOSurfaceHeight, n); CFRelease(n);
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

// --- Core Hardware Operations ---

int msr_transform(msr_ctx_t *ctx,
                    IOSurfaceRef src,
                    IOSurfaceRef dst,
                    const msr_transform_opts_t *opts) {
    if (!ctx || !src || !dst) return kIOReturnBadArgument;

    CFMutableDictionaryRef dict = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    if (opts) {
        if (opts->filter == MSR_FILTER_ASE_DIRECTIONAL) {
            CFDictionarySetValue(dict, ctx->kDirectionalScaling, kCFBooleanTrue);
        } else if (opts->filter == MSR_FILTER_NEAREST) {
            CFDictionarySetValue(dict, ctx->kUseNearestFilter, kCFBooleanTrue);
        }
        if (opts->enhance) CFDictionarySetValue(dict, ctx->kEnhance, kCFBooleanTrue);
        if (opts->noise_estimation) CFDictionarySetValue(dict, ctx->kNoiseEstimation, kCFBooleanTrue);
        if (opts->hdr) CFDictionarySetValue(dict, ctx->kHDR, kCFBooleanTrue);
        if (opts->lock_in_scaler) CFDictionarySetValue(dict, ctx->kLockInScaler, kCFBooleanTrue);
        if (opts->force_max_speed) CFDictionarySetValue(dict, ctx->kForceMaxSpeed, kCFBooleanTrue);
        if (opts->transform != MSR_TRANSFORM_NONE) {
            int tf = (int)opts->transform;
            CFNumberRef n = CFNumberCreate(NULL, kCFNumberIntType, &tf);
            CFDictionarySetValue(dict, ctx->kSymmetricTransform, n);
            CFRelease(n);
        }
    }

    IOReturn kr = ctx->pTransform(ctx->accel, src, dst, dict, NULL, NULL);
    CFRelease(dict);
    return (int)kr;
}

int msr_upscale_ase(msr_ctx_t *ctx, IOSurfaceRef src, IOSurfaceRef dst) {
    msr_transform_opts_t opts = {
        .filter = MSR_FILTER_ASE_DIRECTIONAL,
        .force_max_speed = true,
    };
    return msr_transform(ctx, src, dst, &opts);
}

int msr_upscale_polyphase(msr_ctx_t *ctx, IOSurfaceRef src, IOSurfaceRef dst) {
    msr_transform_opts_t opts = {
        .filter = MSR_FILTER_POLYPHASE,
        .force_max_speed = true,
    };
    return msr_transform(ctx, src, dst, &opts);
}

int msr_enhance_nv12(msr_ctx_t *ctx, IOSurfaceRef src_nv12, IOSurfaceRef dst_nv12) {
    msr_transform_opts_t opts = {
        .filter = MSR_FILTER_ASE_DIRECTIONAL,
        .enhance = true,
        .force_max_speed = true,
    };
    return msr_transform(ctx, src_nv12, dst_nv12, &opts);
}

int msr_enhance_bgra(msr_ctx_t *ctx, IOSurfaceRef src_bgra, IOSurfaceRef dst_bgra) {
    if (!ctx || !src_bgra || !dst_bgra) return kIOReturnBadArgument;
    int w = (int)IOSurfaceGetWidth(src_bgra);
    int h = (int)IOSurfaceGetHeight(src_bgra);
    // NV12 requires even dimensions
    int nw = w & ~1;
    int nh = h & ~1;
    if (nw < 32 || nh < 32) return kIOReturnBadArgument;

    if (!ctx->scratch_nv12_a || ctx->scratch_nv12_w != nw || ctx->scratch_nv12_h != nh) {
        if (ctx->scratch_nv12_a) CFRelease(ctx->scratch_nv12_a);
        if (ctx->scratch_nv12_b) CFRelease(ctx->scratch_nv12_b);
        ctx->scratch_nv12_a = msr_surface_create_nv12(nw, nh, true);
        ctx->scratch_nv12_b = msr_surface_create_nv12(nw, nh, true);
        ctx->scratch_nv12_w = nw;
        ctx->scratch_nv12_h = nh;
        if (!ctx->scratch_nv12_a || !ctx->scratch_nv12_b) return kIOReturnNoMemory;
    }

    // 1. Hardware CSC: BGRA -> NV12
    msr_transform_opts_t csc = { .filter = MSR_FILTER_POLYPHASE, .force_max_speed = true };
    int r = msr_transform(ctx, src_bgra, ctx->scratch_nv12_a, &csc);
    if (r != 0) return r;

    // 2. Hardware MSR_ASE_CORE Enhance on NV12
    r = msr_enhance_nv12(ctx, ctx->scratch_nv12_a, ctx->scratch_nv12_b);
    if (r != 0) return r;

    // 3. Hardware CSC: NV12 -> BGRA (also upscales if dst_bgra is larger!)
    msr_transform_opts_t back = { .filter = MSR_FILTER_ASE_DIRECTIONAL, .force_max_speed = true };
    return msr_transform(ctx, ctx->scratch_nv12_b, dst_bgra, &back);
}

int msr_conv2d_separable(msr_ctx_t *ctx,
                           IOSurfaceRef src,
                           IOSurfaceRef dst,
                           const float *h_kernel,
                           int h_len,
                           const float *v_kernel,
                           int v_len) {
    if (!ctx || !ctx->pSetCustomFilter || !src || !dst) return kIOReturnBadArgument;

    int vt = ctx->caps.v_taps > 0 ? ctx->caps.v_taps : 9;
    int ht = ctx->caps.h_taps > 0 ? ctx->caps.h_taps : 15;
    int vp = ctx->caps.v_phases > 0 ? ctx->caps.v_phases : 32;
    int hp = ctx->caps.h_phases > 0 ? ctx->caps.h_phases : 32;
    int frac_bits = ctx->caps.coeff_post_bits > 0 ? ctx->caps.coeff_post_bits : 12;
    float q_scale = (float)(1 << frac_bits);

    if (h_kernel && (h_len <= 0 || h_len > ht)) return kIOReturnBadArgument;
    if (v_kernel && (v_len <= 0 || v_len > vt)) return kIOReturnBadArgument;

    // Center kernels into full hardware tap arrays.
    // Hardware computes cross-correlation: out[y,x] = sum src[y+dy, x+dx] * k[center+d],
    // so we reverse the input kernels here to perform standard mathematical convolution.
    float v_full[16] = {0};
    float h_full[32] = {0};

    if (v_kernel) {
        int vc = vt / 2;
        int kc = v_len / 2;
        for (int i = 0; i < v_len; i++) {
            int dst_idx = vc + (kc - i);
            if (dst_idx >= 0 && dst_idx < vt) v_full[dst_idx] = v_kernel[i];
        }
    } else {
        v_full[vt / 2] = 1.0f;
    }

    if (h_kernel) {
        int hc = ht / 2;
        int kc = h_len / 2;
        for (int i = 0; i < h_len; i++) {
            int dst_idx = hc + (kc - i);
            if (dst_idx >= 0 && dst_idx < ht) h_full[dst_idx] = h_kernel[i];
        }
    } else {
        h_full[ht / 2] = 1.0f;
    }

    size_t total_elems = (size_t)(2 * vt * vp + 2 * ht * hp);
    int32_t *coeffs = calloc(total_elems, sizeof(int32_t));
    if (!coeffs) return kIOReturnNoMemory;

    int32_t *p = coeffs;
    for (int tbl = 0; tbl < 2; tbl++) {
        for (int t = 0; t < vt; t++) {
            int32_t qv = (int32_t)lroundf(v_full[t] * q_scale);
            for (int ph = 0; ph < vp; ph++) p[t * vp + ph] = qv;
        }
        p += vt * vp;
    }
    for (int tbl = 0; tbl < 2; tbl++) {
        for (int t = 0; t < ht; t++) {
            int32_t qv = (int32_t)lroundf(h_full[t] * q_scale);
            for (int ph = 0; ph < hp; ph++) p[t * hp + ph] = qv;
        }
        p += ht * hp;
    }

    IOReturn kr = ctx->pSetCustomFilter(ctx->accel, 0x10000, (uint32_t)vt, (uint32_t)vp,
                                        0x10000, (uint32_t)ht, (uint32_t)hp, coeffs);
    free(coeffs);
    if (kr != kIOReturnSuccess) return (int)kr;

    CFMutableDictionaryRef dict = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFDictionarySetValue(dict, ctx->kUseCustomFilter, kCFBooleanTrue);
    CFDictionarySetValue(dict, ctx->kLockInScaler, kCFBooleanTrue);
    CFDictionarySetValue(dict, ctx->kForceMaxSpeed, kCFBooleanTrue);

    kr = ctx->pTransform(ctx->accel, src, dst, dict, NULL, NULL);
    CFRelease(dict);
    return (int)kr;
}

int msr_histogram(msr_ctx_t *ctx,
                    IOSurfaceRef src,
                    IOSurfaceRef dst_opt,
                    const msr_rect_t *roi_opt,
                    msr_histogram_t *out) {
    if (!ctx || !ctx->pGetHistogram || !src || !out) return kIOReturnBadArgument;

    int w = (int)IOSurfaceGetWidth(src);
    int h = (int)IOSurfaceGetHeight(src);
    uint32_t fmt = IOSurfaceGetPixelFormat(src);

    IOSurfaceRef dst = dst_opt;
    if (!dst) {
        if (!ctx->scratch_hist || ctx->scratch_hist_w != w || ctx->scratch_hist_h != h || ctx->scratch_hist_fmt != fmt) {
            if (ctx->scratch_hist) CFRelease(ctx->scratch_hist);
            if (fmt == 'RGhA') ctx->scratch_hist = msr_surface_create_fp16(w, h);
            else if (fmt == '420v') ctx->scratch_hist = msr_surface_create_nv12(w, h, false);
            else if (fmt == '420f') ctx->scratch_hist = msr_surface_create_nv12(w, h, true);
            else ctx->scratch_hist = msr_surface_create_bgra(w, h);
            ctx->scratch_hist_w = w;
            ctx->scratch_hist_h = h;
            ctx->scratch_hist_fmt = fmt;
        }
        dst = ctx->scratch_hist;
        if (!dst) return kIOReturnNoMemory;
    }

    int mode = 1; // Mode 1 = full hardware 3x128-bin uniform histogram
    int rx = roi_opt ? (int)roi_opt->x : 0;
    int ry = roi_opt ? (int)roi_opt->y : 0;
    int rw = roi_opt ? (int)roi_opt->width : w;
    int rh = roi_opt ? (int)roi_opt->height : h;

    CFMutableDictionaryRef dict = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFNumberRef n;
    n = CFNumberCreate(NULL, kCFNumberIntType, &mode); CFDictionarySetValue(dict, ctx->kHistBinMode, n); CFRelease(n);
    n = CFNumberCreate(NULL, kCFNumberIntType, &rx);   CFDictionarySetValue(dict, ctx->kHistOffsetX, n); CFRelease(n);
    n = CFNumberCreate(NULL, kCFNumberIntType, &ry);   CFDictionarySetValue(dict, ctx->kHistOffsetY, n); CFRelease(n);
    n = CFNumberCreate(NULL, kCFNumberIntType, &rw);   CFDictionarySetValue(dict, ctx->kHistWidth, n);   CFRelease(n);
    n = CFNumberCreate(NULL, kCFNumberIntType, &rh);   CFDictionarySetValue(dict, ctx->kHistHeight, n);  CFRelease(n);
    CFDictionarySetValue(dict, ctx->kForceMaxSpeed, kCFBooleanTrue);

    IOReturn kr = ctx->pTransform(ctx->accel, src, dst, dict, NULL, NULL);
    CFRelease(dict);
    if (kr != kIOReturnSuccess) return (int)kr;

    iosa_histogram_raw_t raw;
    memset(&raw, 0, sizeof(raw));
    kr = ctx->pGetHistogram(ctx->accel, &raw);
    if (kr != kIOReturnSuccess) return (int)kr;

    memset(out, 0, sizeof(*out));
    out->num_bins = raw.numBins > 128 ? 128 : raw.numBins;
    for (int c = 0; c < 3; c++) {
        uint64_t sum = 0;
        for (uint32_t b = 0; b < out->num_bins; b++) {
            uint32_t v = raw.ch[c] ? raw.ch[c][b] : 0;
            out->bins[c][b] = v;
            sum += v;
        }
        out->channel_sums[c] = sum;
    }
    return 0;
}

// --- Unprivileged IOReport Energy Telemetry ---

typedef CFDictionaryRef (*fn_IORCopyChannels)(CFStringRef, CFStringRef, uint64_t, uint64_t, uint64_t);
typedef CFTypeRef (*fn_IORCreateSub)(void *, CFMutableDictionaryRef, CFMutableDictionaryRef *, uint64_t, CFTypeRef);
typedef CFDictionaryRef (*fn_IORCreateSamples)(CFTypeRef, CFMutableDictionaryRef, CFTypeRef);
typedef CFDictionaryRef (*fn_IORCreateDelta)(CFDictionaryRef, CFDictionaryRef, CFTypeRef);
typedef int (*fn_IORIterate)(CFDictionaryRef, int (^)(CFDictionaryRef));
typedef CFStringRef (*fn_IORGetName)(CFDictionaryRef);
typedef CFStringRef (*fn_IORGetUnit)(CFDictionaryRef);
typedef int64_t (*fn_IORGetInt)(CFDictionaryRef, int32_t);

struct msr_power {
    void *dl_handle;
    CFTypeRef sub;
    CFMutableDictionaryRef sub_ch;
    CFDictionaryRef start_sample;
    double start_time;

    fn_IORCreateSamples pCreateSamples;
    fn_IORCreateDelta pCreateDelta;
    fn_IORIterate pIterate;
    fn_IORGetName pGetName;
    fn_IORGetUnit pGetUnit;
    fn_IORGetInt pGetInt;
};

msr_power_t *msr_power_open(void) {
    void *h = dlopen("/usr/lib/libIOReport.dylib", RTLD_NOW);
    if (!h) return NULL;

    fn_IORCopyChannels pCopy = (fn_IORCopyChannels)dlsym(h, "IOReportCopyChannelsInGroup");
    fn_IORCreateSub pSub = (fn_IORCreateSub)dlsym(h, "IOReportCreateSubscription");
    if (!pCopy || !pSub) {
        dlclose(h);
        return NULL;
    }

    CFDictionaryRef ch = pCopy(CFSTR("Energy Model"), NULL, 0, 0, 0);
    if (!ch) {
        dlclose(h);
        return NULL;
    }
    CFMutableDictionaryRef mch = CFDictionaryCreateMutableCopy(NULL, 0, ch);
    CFRelease(ch);

    CFMutableDictionaryRef sub_ch = NULL;
    CFTypeRef sub = pSub(NULL, mch, &sub_ch, 0, NULL);
    CFRelease(mch);
    if (!sub || !sub_ch) {
        if (sub) CFRelease(sub);
        if (sub_ch) CFRelease(sub_ch);
        dlclose(h);
        return NULL;
    }

    msr_power_t *pwr = calloc(1, sizeof(msr_power_t));
    pwr->dl_handle = h;
    pwr->sub = sub;
    pwr->sub_ch = sub_ch;
    pwr->pCreateSamples = (fn_IORCreateSamples)dlsym(h, "IOReportCreateSamples");
    pwr->pCreateDelta = (fn_IORCreateDelta)dlsym(h, "IOReportCreateSamplesDelta");
    pwr->pIterate = (fn_IORIterate)dlsym(h, "IOReportIterate");
    pwr->pGetName = (fn_IORGetName)dlsym(h, "IOReportChannelGetChannelName");
    pwr->pGetUnit = (fn_IORGetUnit)dlsym(h, "IOReportChannelGetUnitLabel");
    pwr->pGetInt = (fn_IORGetInt)dlsym(h, "IOReportSimpleGetIntegerValue");
    return pwr;
}

void msr_power_close(msr_power_t *pwr) {
    if (!pwr) return;
    if (pwr->start_sample) CFRelease(pwr->start_sample);
    if (pwr->sub) CFRelease(pwr->sub);
    if (pwr->sub_ch) CFRelease(pwr->sub_ch);
    if (pwr->dl_handle) dlclose(pwr->dl_handle);
    free(pwr);
}

int msr_power_begin(msr_power_t *pwr) {
    if (!pwr || !pwr->pCreateSamples) return -1;
    if (pwr->start_sample) {
        CFRelease(pwr->start_sample);
        pwr->start_sample = NULL;
    }
    pwr->start_sample = pwr->pCreateSamples(pwr->sub, pwr->sub_ch, NULL);
    pwr->start_time = monotonic_sec();
    return pwr->start_sample ? 0 : -1;
}

int msr_power_end(msr_power_t *pwr, msr_power_sample_t *out) {
    if (!pwr || !out || !pwr->start_sample) return -1;
    double dt = monotonic_sec() - pwr->start_time;
    if (dt <= 0.0) dt = 1e-6;

    CFDictionaryRef end_sample = pwr->pCreateSamples(pwr->sub, pwr->sub_ch, NULL);
    if (!end_sample) return -1;
    CFDictionaryRef delta = pwr->pCreateDelta(pwr->start_sample, end_sample, NULL);
    CFRelease(end_sample);
    CFRelease(pwr->start_sample);
    pwr->start_sample = NULL;
    if (!delta) return -1;

    __block msr_power_sample_t res = { .elapsed_s = dt };
    pwr->pIterate(delta, ^int(CFDictionaryRef item) {
        CFStringRef nm = pwr->pGetName(item);
        if (!nm) return 0;
        char nbuf[128] = {0}, ubuf[32] = {0};
        CFStringGetCString(nm, nbuf, sizeof(nbuf), kCFStringEncodingUTF8);
        CFStringRef un = pwr->pGetUnit(item);
        if (un) CFStringGetCString(un, ubuf, sizeof(ubuf), kCFStringEncodingUTF8);

        int64_t val = pwr->pGetInt(item, 0);
        double watts = 0.0;
        if (strcmp(ubuf, "nJ") == 0) watts = (double)val / 1e9 / dt;
        else if (strcmp(ubuf, "uJ") == 0) watts = (double)val / 1e6 / dt;
        else if (strcmp(ubuf, "mJ") == 0) watts = (double)val / 1e3 / dt;

        if (strcmp(nbuf, "MSR") == 0) res.msr_watts = watts;
        else if (strcmp(nbuf, "GPU Energy") == 0 || (strcmp(nbuf, "GPU") == 0 && res.gpu_watts == 0.0)) res.gpu_watts = watts;
        else if (strcmp(nbuf, "ANE") == 0) res.ane_watts = watts;
        else if (strcmp(nbuf, "DRAM") == 0) res.dram_watts = watts;
        return 0;
    });

    CFRelease(delta);
    *out = res;
    return 0;
}
