// SPDX-License-Identifier: MIT
// PJE110 camera integration hooks for 24A446 cameracaptured (loaded via ISP.mediacapture).
// Eliminates the broken VM "Default" D94 fallback, suppresses failing Portrait/SDOF CI prewarm
// shaders, and maps the three working CMIO sensors to Back Wide, Front, and Back Ultra Wide.
#import <Foundation/Foundation.h>
#import <dlfcn.h>
#import <fcntl.h>
#import <objc/runtime.h>
#import <pthread.h>
#import <os/log.h>
#import <IOSurface/IOSurfaceRef.h>
#include "AstonCameraFrame.h"
#import <string.h>
#import <stdarg.h>
#import <time.h>
#import <unistd.h>
#import "AstonCameraIdentity.h"

typedef void *(*GetDerivedStorage)(CFTypeRef);
typedef void *(*AstonDeviceInitIMP)(void *, SEL, CFTypeRef, __unsafe_unretained NSString *);
typedef void *(*AstonCopyStreamsIMP)(void *, SEL, __unsafe_unretained id, int32_t *);
typedef void *(*AstonBackingInitIMP)(
    void *, SEL, uint32_t,
    __unsafe_unretained id, __unsafe_unretained id, __unsafe_unretained id,
    __unsafe_unretained id, __unsafe_unretained id, __unsafe_unretained id);

enum { DeviceUnavailable = -12786 };

typedef struct {
    unsigned mode;
    NSString *__unsafe_unretained uniqueID;
    NSString *__unsafe_unretained name;
    int position;
    int deviceType;
    const char *portTypeSym;
    NSString *__unsafe_unretained portFallback;
} AstonRoleSpec;

static const AstonRoleSpec kAstonRoles[3] = {
    {
        ASTON_CAM_MODE_IMX890,
        @"com.apple.avfoundation.avcapturedevice.built-in_video:0",
        @"Back Camera",
        1,
        2,
        "kFigCapturePortType_BackFacingCamera",
        @"PortTypeBack",
    },
    {
        ASTON_CAM_MODE_S5K3P9,
        @"com.apple.avfoundation.avcapturedevice.built-in_video:1",
        @"Front Camera",
        2,
        2,
        "kFigCapturePortType_FrontFacingCamera",
        @"PortTypeFront",
    },
    {
        ASTON_CAM_MODE_IMX355,
        @"com.apple.avfoundation.avcapturedevice.built-in_video:5",
        @"Back Ultra Wide Camera",
        1,
        7,
        "kFigCapturePortType_BackFacingSuperWideCamera",
        @"PortTypeBackSuperWide",
    },
};

static NSString *gAstonUUIDs[3] = {nil, nil, nil};
static AstonDeviceInitIMP gOrigDeviceInit = NULL;
static AstonCopyStreamsIMP gOrigCopyStreams = NULL;
static AstonBackingInitIMP gOrigBackingInit = NULL;
typedef int32_t (*AstonStreamSetter)(void *, SEL, CFStringRef, __unsafe_unretained id);
static AstonStreamSetter gSetStreamProperty;

typedef void (*AstonRenderSampleIMP)(void *, SEL, CFTypeRef, __unsafe_unretained id);
typedef uint64_t (*AstonBufferID64IMP)(void *, SEL, CFTypeRef);
typedef uint32_t (*AstonBufferID32IMP)(void *, SEL, CFTypeRef);
typedef BOOL (*AstonGraphStopIMP)(void *, SEL, __unsafe_unretained id *);

static AstonRenderSampleIMP gOrigStitcherRender = NULL;
static AstonRenderSampleIMP gOrigImageQueueRender = NULL;
static AstonBufferID64IMP gOrigBufferID64 = NULL;
static AstonBufferID32IMP gOrigBufferID32 = NULL;
static AstonGraphStopIMP gOrigGraphStop = NULL;

typedef CFTypeRef (*AstonCMSampleGetBufFn)(CFTypeRef);
typedef CFTypeRef (*AstonCVGetSurfaceFn)(CFTypeRef);
typedef size_t (*AstonCVGetSizeFn)(CFTypeRef);
typedef uint32_t (*AstonCVGetFmtFn)(CFTypeRef);
typedef size_t (*AstonCVGetPlaneBprFn)(CFTypeRef, size_t);
typedef uint32_t (*AstonSurfaceU32Fn)(CFTypeRef);
typedef size_t (*AstonSurfaceSizeFn)(CFTypeRef);
typedef size_t (*AstonSurfacePlaneSizeFn)(CFTypeRef, size_t);

static AstonCMSampleGetBufFn gCMSampleGetImageBuf = NULL;
static AstonCVGetSurfaceFn gCVGetIOSurface = NULL;
static AstonCVGetSizeFn gCVGetWidth = NULL;
static AstonCVGetSizeFn gCVGetHeight = NULL;
static AstonCVGetFmtFn gCVGetPixFmt = NULL;
static AstonCVGetSizeFn gCVGetPlanes = NULL;
static AstonCVGetPlaneBprFn gCVGetBprPlane = NULL;
static AstonSurfaceU32Fn gSurfGetID = NULL;
static AstonSurfaceSizeFn gSurfGetWidth = NULL;
static AstonSurfaceSizeFn gSurfGetHeight = NULL;
static AstonSurfaceU32Fn gSurfGetFmt = NULL;
static AstonSurfaceSizeFn gSurfGetPlanes = NULL;
static AstonSurfacePlaneSizeFn gSurfGetBprPlane = NULL;

static pthread_mutex_t gTraceLock = PTHREAD_MUTEX_INITIALIZER;
static size_t gTraceBytes = 0;
static const size_t kAstonTraceMaxBytes = 64u * 1024u;
static NSString *gTracePath = nil;
static uint64_t gTraceStartMs = 0;
static unsigned gStitcherCalls = 0;
static unsigned gIqCalls = 0;
static unsigned gBufIdCalls = 0;

static uint64_t aston_mono_ms(void) {
    struct timespec ts = {0, 0};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000ULL);
}

static void aston_trace(NSString *fmt, ...) NS_FORMAT_FUNCTION(1, 2);
static void aston_trace(NSString *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    NSString *msg = [[NSString alloc] initWithFormat:fmt arguments:ap];
    va_end(ap);
    // Only publish the sample layout, hook state and render timings. Keep
    // arbitrary output keys and buffer registration tokens in the local trace.
    if ([fmt hasPrefix:@"iq."] || [fmt hasPrefix:@"stitcher."] ||
        [fmt hasPrefix:@"graph.stop."] || [fmt hasPrefix:@"hooks "]) {
        os_log(OS_LOG_DEFAULT, "[AstonCameraDevice] %{public}s", msg.UTF8String);
    } else {
        NSLog(@"[AstonCameraDevice] %@", msg);
    }

    pthread_mutex_lock(&gTraceLock);
    if (!gTracePath) {
        gTracePath = [NSTemporaryDirectory() stringByAppendingPathComponent:@"aston-device-trace.log"];
        gTraceStartMs = aston_mono_ms();
        gTraceBytes = 0;
        const char *p = gTracePath.fileSystemRepresentation;
        if (p) {
            int fd = open(p, O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (fd >= 0) close(fd);
        }
    }
    if (gTraceBytes < kAstonTraceMaxBytes && gTracePath) {
        uint64_t dt = aston_mono_ms() - gTraceStartMs;
        NSString *line = [NSString stringWithFormat:@"[%llu] %@\n", (unsigned long long)dt, msg];
        const char *utf8 = line.UTF8String;
        const char *p = gTracePath.fileSystemRepresentation;
        if (utf8 && p) {
            size_t len = strlen(utf8);
            int fd = open(p, O_WRONLY | O_CREAT | O_APPEND, 0644);
            if (fd >= 0) {
                ssize_t w = write(fd, utf8, len);
                if (w > 0) gTraceBytes += (size_t)w;
                close(fd);
            }
        }
    }
    pthread_mutex_unlock(&gTraceLock);
}

static void aston_resolve_media_syms(void) {
    gCMSampleGetImageBuf = (AstonCMSampleGetBufFn)dlsym(RTLD_DEFAULT, "CMSampleBufferGetImageBuffer");
    gCVGetIOSurface = (AstonCVGetSurfaceFn)dlsym(RTLD_DEFAULT, "CVPixelBufferGetIOSurface");
    gCVGetWidth = (AstonCVGetSizeFn)dlsym(RTLD_DEFAULT, "CVPixelBufferGetWidth");
    gCVGetHeight = (AstonCVGetSizeFn)dlsym(RTLD_DEFAULT, "CVPixelBufferGetHeight");
    gCVGetPixFmt = (AstonCVGetFmtFn)dlsym(RTLD_DEFAULT, "CVPixelBufferGetPixelFormatType");
    gCVGetPlanes = (AstonCVGetSizeFn)dlsym(RTLD_DEFAULT, "CVPixelBufferGetPlaneCount");
    gCVGetBprPlane = (AstonCVGetPlaneBprFn)dlsym(RTLD_DEFAULT, "CVPixelBufferGetBytesPerRowOfPlane");
    gSurfGetID = (AstonSurfaceU32Fn)dlsym(RTLD_DEFAULT, "IOSurfaceGetID");
    gSurfGetWidth = (AstonSurfaceSizeFn)dlsym(RTLD_DEFAULT, "IOSurfaceGetWidth");
    gSurfGetHeight = (AstonSurfaceSizeFn)dlsym(RTLD_DEFAULT, "IOSurfaceGetHeight");
    gSurfGetFmt = (AstonSurfaceU32Fn)dlsym(RTLD_DEFAULT, "IOSurfaceGetPixelFormat");
    gSurfGetPlanes = (AstonSurfaceSizeFn)dlsym(RTLD_DEFAULT, "IOSurfaceGetPlaneCount");
    gSurfGetBprPlane = (AstonSurfacePlaneSizeFn)dlsym(RTLD_DEFAULT, "IOSurfaceGetBytesPerRowOfPlane");
}

static NSString *aston_fourcc(uint32_t code) {
    char c[5] = {
        (char)((code >> 24) & 0xff),
        (char)((code >> 16) & 0xff),
        (char)((code >> 8) & 0xff),
        (char)(code & 0xff),
        0,
    };
    return [NSString stringWithUTF8String:c] ?: [NSString stringWithFormat:@"0x%08x", code];
}

static NSString *aston_describe_surface(CFTypeRef surf) {
    if (!surf) return @"surf=nil";
    uint32_t sid = gSurfGetID ? gSurfGetID(surf) : 0;
    size_t w = gSurfGetWidth ? gSurfGetWidth(surf) : 0;
    size_t h = gSurfGetHeight ? gSurfGetHeight(surf) : 0;
    uint32_t fmt = gSurfGetFmt ? gSurfGetFmt(surf) : 0;
    size_t planes = gSurfGetPlanes ? gSurfGetPlanes(surf) : 0;
    size_t bpr0 = (gSurfGetBprPlane && planes > 0) ? gSurfGetBprPlane(surf, 0) : 0;
    size_t bpr1 = (gSurfGetBprPlane && planes > 1) ? gSurfGetBprPlane(surf, 1) : 0;
    return [NSString stringWithFormat:@"sid=%u %zux%zu fmt=%@ planes=%zu bpr=%zu/%zu",
            sid, w, h, aston_fourcc(fmt), planes, bpr0, bpr1];
}

static NSString *aston_describe_sample(CFTypeRef sbuf) {
    if (!sbuf || !gCMSampleGetImageBuf) return @"sbuf=nil";
    CFTypeRef pb = gCMSampleGetImageBuf(sbuf);
    if (!pb) return @"pb=nil";
    size_t w = gCVGetWidth ? gCVGetWidth(pb) : 0;
    size_t h = gCVGetHeight ? gCVGetHeight(pb) : 0;
    uint32_t fmt = gCVGetPixFmt ? gCVGetPixFmt(pb) : 0;
    size_t planes = gCVGetPlanes ? gCVGetPlanes(pb) : 0;
    size_t bpr0 = (gCVGetBprPlane && planes > 0) ? gCVGetBprPlane(pb, 0) : 0;
    size_t bpr1 = (gCVGetBprPlane && planes > 1) ? gCVGetBprPlane(pb, 1) : 0;
    CFTypeRef surf = gCVGetIOSurface ? gCVGetIOSurface(pb) : NULL;
    uint32_t sid = (surf && gSurfGetID) ? gSurfGetID(surf) : 0;
    return [NSString stringWithFormat:@"%zux%zu fmt=%@ planes=%zu bpr=%zu/%zu surf=%u",
            w, h, aston_fourcc(fmt), planes, bpr0, bpr1, sid];
}

static BOOL aston_should_log_frame(unsigned n) {
    return n == 1 || n == 2 || n == 5 || n == 20 || n == 50 || (n % 250 == 0);
}

static NSString *aston_sym_str(const char *sym, NSString *fallback) {
    const void *const *ptr = (const void *const *)dlsym(RTLD_DEFAULT, sym);
    if (ptr && *ptr) {
        CFTypeRef ref = (CFTypeRef)*ptr;
        if (CFGetTypeID(ref) == CFStringGetTypeID()) {
            return (__bridge NSString *)ref;
        }
    }
    return fallback;
}

static BOOL aston_cf_eq_str(const void *ptr, NSString *expected) {
    if (!ptr || !expected) return NO;
    CFTypeRef ref = (CFTypeRef)ptr;
    if (CFGetTypeID(ref) != CFStringGetTypeID()) return NO;
    return [(__bridge NSString *)ref compare:expected options:NSCaseInsensitiveSearch] == NSOrderedSame;
}

static BOOL aston_cf_has_prefix(const void *ptr, NSString *prefix) {
    if (!ptr || !prefix) return NO;
    CFTypeRef ref = (CFTypeRef)ptr;
    if (CFGetTypeID(ref) != CFStringGetTypeID()) return NO;
    return [(__bridge NSString *)ref hasPrefix:prefix];
}

static NSInteger aston_role_index_for_uuid(NSString *uuidStr) {
    if (![uuidStr isKindOfClass:[NSString class]]) return -1;
    for (NSInteger i = 0; i < 3; ++i) {
        if (gAstonUUIDs[i] &&
            [uuidStr compare:gAstonUUIDs[i] options:NSCaseInsensitiveSearch] == NSOrderedSame) {
            return i;
        }
    }
    return -1;
}

static void aston_noop_prewarm_portrait(void *rawSelf, SEL _cmd, NSInteger version, BOOL semantic) {
    (void)rawSelf;
    (void)_cmd;
    (void)version;
    (void)semantic;
}

static void aston_noop_prewarm_sdof(void *rawSelf, SEL _cmd) {
    (void)rawSelf;
    (void)_cmd;
}

static void *aston_device_init_hook(
    void *rawSelf, SEL _cmd, CFTypeRef figDev, __unsafe_unretained NSString *deviceID) {
    @autoreleasepool {
        NSInteger roleIdx = aston_role_index_for_uuid(deviceID);
        if (figDev && roleIdx > 0) {
            GetDerivedStorage getStorage = (GetDerivedStorage)dlsym(
                RTLD_DEFAULT, "CMBaseObjectGetDerivedStorage");
            if (getStorage) {
                void **devS = (void **)getStorage(figDev);
                if (devS && aston_cf_eq_str(devS[0], deviceID) && devS[1]) {
                    id streamArrObj = (__bridge id)devS[1];
                    if ([streamArrObj isKindOfClass:[NSArray class]] &&
                        [(NSArray *)streamArrObj count] == 1) {
                        CFTypeRef st = (__bridge CFTypeRef)[(NSArray *)streamArrObj objectAtIndex:0];
                        void **stS = (void **)getStorage(st);
                        if (stS && stS[0] == (const void *)st &&
                            aston_cf_has_prefix(stS[3], @"PortType") &&
                            aston_cf_eq_str(stS[6], deviceID)) {
                            NSString *targetPort = aston_sym_str(
                                kAstonRoles[roleIdx].portTypeSym, kAstonRoles[roleIdx].portFallback);
                            if (!aston_cf_eq_str(stS[3], targetPort)) {
                                CFTypeRef oldPort = (CFTypeRef)stS[3];
                                stS[3] = (void *)CFRetain((__bridge CFTypeRef)targetPort);
                                CFRelease(oldPort);
                                NSLog(@"[AstonCameraDevice] stream port %@ -> %@",
                                      kAstonRoles[roleIdx].name, targetPort);
                            }
                        }
                    }
                }
            }
        }
    }
    return gOrigDeviceInit(rawSelf, _cmd, figDev, deviceID);
}

@interface NSObject (AstonDeviceIDSelector)
- (NSString *)deviceID;
- (NSString *)uniqueID;
@end

// 24A446 assigns handlers for optional ISP outputs even on a single CMIO
// stream. CMIO accepts PrimaryScaler, IntermediateTap and StillImage but
// rejects a dictionary containing any of the nine keys below, even when
// that output is disabled. Preserve all other keys and the actual callbacks.
static NSDictionary *aston_cmio_outputs(NSDictionary *outputs, BOOL enabled, unsigned *removed) {
    *removed = 0;
    if (![outputs isKindOfClass:[NSDictionary class]]) return outputs;
    NSString *const unsupported[] = {
        @"SecondaryScaler", @"Raw", @"HueMap", @"ProResRaw", @"StillImageIntermediateTap",
        @"StillImageQuadra", @"StillImageRaw", @"Depth", @"PointCloud"
    };
    NSMutableDictionary *filtered = nil;
    for (unsigned i = 0; i < sizeof(unsupported) / sizeof(unsupported[0]); ++i) {
        id value = [outputs objectForKey:unsupported[i]];
        if (!value) continue;
        // Do not acknowledge an explicit request to enable an unavailable output.
        if (enabled && (![value isKindOfClass:[NSNumber class]] || [value boolValue])) continue;
        if (!filtered) filtered = [outputs mutableCopy];
        [filtered removeObjectForKey:unsupported[i]];
        *removed |= 1u << i;
    }
    return filtered ? [filtered copy] : outputs;
}

static int32_t aston_set_stream_property(void *rawSelf, SEL cmd,
                                         CFStringRef key, __unsafe_unretained id value) {
    NSString *name = (__bridge NSString *)key;
    BOOL enabled = [name isEqualToString:@"VideoOutputsEnabled"];
    if (!enabled && ![name isEqualToString:@"VideoOutputHandlers"])
        return gSetStreamProperty(rawSelf, cmd, key, value);
    id stream = (__bridge id)rawSelf;
    NSInteger role = aston_role_index_for_uuid([stream uniqueID]);
    if (role < 0) return gSetStreamProperty(rawSelf, cmd, key, value);
    unsigned removed;
    NSDictionary *outputs = aston_cmio_outputs(value, enabled, &removed);
    int32_t rc = gSetStreamProperty(rawSelf, cmd, key, outputs);
    if (removed || rc) {
        NSString *keysDesc = rc && [outputs isKindOfClass:[NSDictionary class]]
            ? [[(NSDictionary *)outputs allKeys] componentsJoinedByString:@","] : @"";
        aston_trace(@"outputs role=%ld enabled=%d omitted=0x%x rc=%d keys=%@",
                    (long)role, enabled ? 1 : 0, removed, rc, keysDesc);
    }
    return rc;
}

// Only inspect the two NV12 preview boundaries. A hardware scaler on an
// Apple board updates the IOSurface seed, while a software writer can reuse
// the same seed. AdrenoMetal caches imported planes by that value.
typedef struct {
    AstonSurfaceHistory history;
    uint32_t lastGrid;
    unsigned sampled, changed, repeated, repaired, unavailable;
} AstonPreviewStats;

static pthread_mutex_t gPreviewLock = PTHREAD_MUTEX_INITIALIZER;
static AstonPreviewStats gBeforeStitch, gBeforeDisplay;

static void aston_preview_sample(CFTypeRef sbuf, unsigned n, BOOL display) {
    if (!sbuf || !gCMSampleGetImageBuf || !gCVGetIOSurface) return;
    CFTypeRef pb = gCMSampleGetImageBuf(sbuf);
    IOSurfaceRef surface = pb ? (IOSurfaceRef)gCVGetIOSurface(pb) : NULL;
    if (!surface || IOSurfaceGetPlaneCount(surface) != 2) return;
    uint32_t fmt = IOSurfaceGetPixelFormat(surface);
    if (fmt != 0x34323066u && fmt != 0x34323076u) return;
    uint32_t sid = IOSurfaceGetID(surface);
    if (!sid || pthread_mutex_trylock(&gPreviewLock)) return;
    AstonPreviewStats *stats = display ? &gBeforeDisplay : &gBeforeStitch;
    AstonSurfaceStamp *slot = aston_surface_slot(&stats->history, sid);
    uint32_t seed = IOSurfaceGetSeed(surface);
    BOOL same = slot->surface == sid && slot->seed == seed;
    if (same) ++stats->repeated;
    // No pixel bytes are altered. A write lock publishes a fresh generation
    // only for a recycled preview surface whose producer did not advance it.
    if (same || n <= 5 || n % 5 == 0) {
        uint32_t flags = same ? 0 : kIOSurfaceLockReadOnly;
        if (!IOSurfaceLock(surface, flags, NULL)) {
            const uint8_t *base = IOSurfaceGetBaseAddressOfPlane(surface, 0);
            if (base) {
                uint32_t grid = aston_luma_grid(base, IOSurfaceGetWidthOfPlane(surface, 0),
                                               IOSurfaceGetHeightOfPlane(surface, 0),
                                               IOSurfaceGetBytesPerRowOfPlane(surface, 0));
                if (stats->sampled && grid != stats->lastGrid) ++stats->changed;
                stats->lastGrid = grid;
                ++stats->sampled;
            }
            if (!IOSurfaceUnlock(surface, flags, NULL) && same && IOSurfaceGetSeed(surface) != seed)
                ++stats->repaired;
        } else ++stats->unavailable;
    }
    slot->surface = sid;
    slot->seed = IOSurfaceGetSeed(surface);
    unsigned sampled = stats->sampled, changed = stats->changed, repeated = stats->repeated;
    unsigned repaired = stats->repaired, unavailable = stats->unavailable;
    pthread_mutex_unlock(&gPreviewLock);
    if (n == 1 || n == 10 || n % 30 == 0) {
        os_log(OS_LOG_DEFAULT, "[AstonCameraDevice] boundary=%{public}u frames=%{public}u sampled=%{public}u changed=%{public}u repeated=%{public}u repaired=%{public}u unavailable=%{public}u",
               display ? 1u : 0u, n, sampled, changed, repeated, repaired, unavailable);
    }
}

static void aston_stitcher_render_hook(
    void *rawSelf, SEL _cmd, CFTypeRef sbuf, __unsafe_unretained id input) {
    unsigned n = __atomic_add_fetch(&gStitcherCalls, 1, __ATOMIC_RELAXED);
    uint64_t t0 = aston_mono_ms();
    aston_preview_sample(sbuf, n, NO);
    NSString *desc = aston_should_log_frame(n) ? aston_describe_sample(sbuf) : nil;
    if (desc) aston_trace(@"stitcher.enter #%u %@", n, desc);
    gOrigStitcherRender(rawSelf, _cmd, sbuf, input);
    uint64_t dt = aston_mono_ms() - t0;
    if (desc || dt > 200) aston_trace(@"stitcher.exit #%u dt=%llums", n, (unsigned long long)dt);
}

static void aston_imagequeue_render_hook(
    void *rawSelf, SEL _cmd, CFTypeRef sbuf, __unsafe_unretained id input) {
    unsigned n = __atomic_add_fetch(&gIqCalls, 1, __ATOMIC_RELAXED);
    uint64_t t0 = aston_mono_ms();
    aston_preview_sample(sbuf, n, YES);
    BOOL logNow = aston_should_log_frame(n);
    if (logNow) aston_trace(@"iq.enter #%u %@", n, aston_describe_sample(sbuf));
    gOrigImageQueueRender(rawSelf, _cmd, sbuf, input);
    uint64_t dt = aston_mono_ms() - t0;
    if (logNow || dt > 200) aston_trace(@"iq.exit #%u dt=%llums", n, (unsigned long long)dt);
}

static uint64_t aston_buffer_id64_hook(void *rawSelf, SEL _cmd, CFTypeRef surf) {
    unsigned n = __atomic_add_fetch(&gBufIdCalls, 1, __ATOMIC_RELAXED);
    uint64_t t0 = aston_mono_ms();
    BOOL logNow = (n <= 16 || (n % 250 == 0));
    if (logNow) aston_trace(@"bufid64.enter #%u %@", n, aston_describe_surface(surf));
    uint64_t bid = gOrigBufferID64(rawSelf, _cmd, surf);
    uint64_t dt = aston_mono_ms() - t0;
    if (logNow || dt > 200) {
        aston_trace(@"bufid64.exit #%u bid=0x%llx dt=%llums", n, (unsigned long long)bid, (unsigned long long)dt);
    }
    return bid;
}

static uint32_t aston_buffer_id32_hook(void *rawSelf, SEL _cmd, CFTypeRef surf) {
    unsigned n = __atomic_add_fetch(&gBufIdCalls, 1, __ATOMIC_RELAXED);
    uint64_t t0 = aston_mono_ms();
    BOOL logNow = (n <= 16 || (n % 250 == 0));
    if (logNow) aston_trace(@"bufid32.enter #%u %@", n, aston_describe_surface(surf));
    uint32_t bid = gOrigBufferID32(rawSelf, _cmd, surf);
    uint64_t dt = aston_mono_ms() - t0;
    if (logNow || dt > 200) {
        aston_trace(@"bufid32.exit #%u bid=0x%x dt=%llums", n, bid, (unsigned long long)dt);
    }
    return bid;
}

static BOOL aston_graph_stop_hook(void *rawSelf, SEL _cmd, __unsafe_unretained id *outErr) {
    uint64_t t0 = aston_mono_ms();
    aston_trace(@"graph.stop.enter");
    BOOL ok = gOrigGraphStop(rawSelf, _cmd, outErr);
    uint64_t dt = aston_mono_ms() - t0;
    aston_trace(@"graph.stop.exit ok=%d dt=%llums", ok ? 1 : 0, (unsigned long long)dt);
    return ok;
}

static void *aston_copy_streams_hook(
    void *rawSelf, SEL _cmd, __unsafe_unretained id portTypes, int32_t *outErr) {
    void *res = gOrigCopyStreams(rawSelf, _cmd, portTypes, outErr);
    if (res && [(__bridge id)res isKindOfClass:[NSArray class]] &&
        [(NSArray *)(__bridge id)res count] > 0) {
        return res;
    }

    NSString *fallbackPort = nil;
    @autoreleasepool {
        id devObj = (__bridge id)rawSelf;
        if (devObj && [devObj respondsToSelector:@selector(deviceID)] &&
            [portTypes isKindOfClass:[NSArray class]] && [(NSArray *)portTypes count] == 1) {
            id reqPort = [(NSArray *)portTypes objectAtIndex:0];
            NSString *backPort = aston_sym_str(
                kAstonRoles[0].portTypeSym, kAstonRoles[0].portFallback);
            if ([reqPort isKindOfClass:[NSString class]] &&
                [(NSString *)reqPort isEqualToString:backPort]) {
                NSInteger roleIdx = aston_role_index_for_uuid([devObj deviceID]);
                if (roleIdx > 0) {
                    fallbackPort = aston_sym_str(
                        kAstonRoles[roleIdx].portTypeSym, kAstonRoles[roleIdx].portFallback);
                }
            }
        }
    }

    if (fallbackPort) {
        if (res) CFRelease((CFTypeRef)res);
        if (outErr) *outErr = 0;
        @autoreleasepool {
            return gOrigCopyStreams(rawSelf, _cmd, @[fallbackPort], outErr);
        }
    }
    return res;
}

static NSDictionary *aston_rewrite_backing_attributes(id attributes, id formats) {
    if (![attributes isKindOfClass:[NSDictionary class]]) return nil;
    NSString *capID = [(NSDictionary *)attributes objectForKey:@"CaptureDeviceID"];
    NSInteger roleIdx = aston_role_index_for_uuid(capID);
    if (roleIdx < 0) return nil;

    const AstonRoleSpec *spec = &kAstonRoles[roleIdx];
    NSMutableDictionary *mut = [(NSDictionary *)attributes mutableCopy];
    [mut setObject:spec->uniqueID forKey:@"UniqueID"];
    [mut setObject:spec->uniqueID forKey:@"ModelID"];
    [mut setObject:@(spec->position) forKey:@"Position"];
    [mut setObject:@(spec->deviceType) forKey:@"DeviceType"];
    [mut setObject:spec->name forKey:@"LocalizedName"];
    [mut setObject:spec->name forKey:@"NonLocalizedName"];

    unsigned long fmtCount = [formats isKindOfClass:[NSArray class]]
        ? (unsigned long)[(NSArray *)formats count] : 0UL;
    NSLog(@"[AstonCameraDevice] backing %@ -> uid=%@ pos=%d type=%d formats=%lu",
          spec->name, spec->uniqueID, spec->position, spec->deviceType, fmtCount);
    return [mut copy];
}

static void *aston_backing_init_hook(
    void *rawSelf, SEL _cmd, uint32_t mediaType,
    __unsafe_unretained id attributes, __unsafe_unretained id cachedProperties,
    __unsafe_unretained id formats, __unsafe_unretained id missingFormatNames,
    __unsafe_unretained id syncIDs, __unsafe_unretained id unsyncIDs) {
    NSDictionary *rewritten = nil;
    @autoreleasepool {
        rewritten = aston_rewrite_backing_attributes(attributes, formats);
    }
    id effectiveAttrs = rewritten ? rewritten : attributes;
    return gOrigBackingInit(
        rawSelf, _cmd, mediaType, effectiveAttrs, cachedProperties,
        formats, missingFormatNames, syncIDs, unsyncIDs);
}

// On 24A446 the missing Apple scaler leaves the FigM2M limits at zero.
// BWPixelTransferNode.m:1788 then rejects each frame before VideoToolbox
// can do the transfer. Use the software bounds verified on SM8550 fuxi.
// Install only on the expected class getters in this capture plug-in.
typedef struct { double width, height; } AstonScale;

static AstonScale aston_upscale(id self, SEL cmd) {
    (void)self; (void)cmd;
    return (AstonScale){16.0, 16.0};
}
static AstonScale aston_downscale(id self, SEL cmd) {
    (void)self; (void)cmd;
    return (AstonScale){0.0625, 0.0625};
}
static uint32_t aston_min_dimension(id self, SEL cmd) {
    (void)self; (void)cmd;
    return 16;
}

static unsigned aston_install_scaling_bounds(void) {
    Class cls = NSClassFromString(@"FigM2MController");
    if (!cls) return 0;
    const char *names[] = {"maxUpscale", "maxDownscale", "minSourceWidth", "minSourceHeight",
                           "minDestinationWidth", "minDestinationHeight"};
    unsigned installed = 0;
    for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); ++i) {
        Method m = class_getClassMethod(cls, sel_registerName(names[i]));
        if (!m || method_getNumberOfArguments(m) != 2) continue;
        char ret[96] = {0};
        method_getReturnType(m, ret, sizeof(ret) - 1);
        if (i < 2) {
            // arm64 returns a two-double size in FP registers.
            if (ret[0] != '{' || !strstr(ret, "=dd}")) continue;
            method_setImplementation(m, i == 0 ? (IMP)aston_upscale : (IMP)aston_downscale);
        } else {
            if (!ret[0] || !strchr("iIqQlL", ret[0])) continue;
            method_setImplementation(m, (IMP)aston_min_dimension);
        }
        installed |= 1u << i;
    }
    return installed;
}

// The 24A446 image includes VCPHEVC but this board has no Apple video
// encoder. Register the real software factory in cameracaptured only.
// Leave the client file-type checks intact. Keep the factory image loaded
// for as long as VideoToolbox can request new sessions.
static void aston_register_still_encoder(void) {
    void *vt = dlopen("/System/Library/Frameworks/VideoToolbox.framework/VideoToolbox", RTLD_LAZY | RTLD_LOCAL);
    void *vcp = dlopen("/System/Library/VideoCodecs/VCPHEVC.videocodec", RTLD_NOW | RTLD_LOCAL);
    typedef int32_t (*RegisterEncoder)(uint32_t, CFDictionaryRef, void *);
    RegisterEncoder install = vt ? (RegisterEncoder)dlsym(vt, "VTRegisterVideoEncoderWithInfo") : NULL;
    void *factory = vcp ? dlsym(vcp, "HEVCVideoEncoder_CreateInstance") : NULL;
    if (!install || !factory) {
        aston_trace(@"hooks hevc software unavailable vt=%d factory=%d", install != NULL, factory != NULL);
        return;
    }
    CFStringRef const *identifier = dlsym(vt, "kVTVideoEncoderList_EncoderID");
    CFStringRef const *name = dlsym(vt, "kVTVideoEncoderList_EncoderName");
    CFStringRef const *hardware = dlsym(vt, "kVTVideoEncoderList_IsHardwareAccelerated");
    if (!identifier || !*identifier || !name || !*name || !hardware || !*hardware) {
        aston_trace(@"hooks hevc software missing encoder keys");
        return;
    }
    NSDictionary *info = @{
        (__bridge NSString *)*identifier: @"com.apple.videotoolbox.videoencoder.hevc.vcp",
        (__bridge NSString *)*name: @"HEVC (VCPHEVC, software)",
        (__bridge NSString *)*hardware: @NO,
    };
    int32_t rc = install(0x68766331u /* hvc1 */, (__bridge CFDictionaryRef)info, factory);
    aston_trace(@"hooks hevc software registration=%d", (int)rc);
}

static void aston_install_hooks(void) {
    static dispatch_once_t onceToken;
    dispatch_once(&onceToken, ^{
        @autoreleasepool {
            for (unsigned i = 0; i < 3; ++i) {
                gAstonUUIDs[i] = aston_camera_id(kAstonRoles[i].mode, 0).UUIDString;
            }

            aston_resolve_media_syms();
            unsigned scaling = aston_install_scaling_bounds();
            aston_register_still_encoder();

            BOOL portraitOK = NO;
            BOOL sdofOK = NO;
            BOOL devInitOK = NO;
            BOOL copyStreamsOK = NO;
            BOOL backingInitOK = NO;
            BOOL stitcherOK = NO;
            BOOL iqRenderOK = NO;
            BOOL bufIdOK = NO;
            BOOL graphStopOK = NO;

            Class rendererCls = NSClassFromString(@"BWCoreImageFilterRenderer");
            if (rendererCls) {
                Method mPortrait = class_getClassMethod(
                    rendererCls, NSSelectorFromString(@"prewarmPortraitFilterVersion:semanticStyleFilters:"));
                if (mPortrait) {
                    method_setImplementation(mPortrait, (IMP)aston_noop_prewarm_portrait);
                    portraitOK = YES;
                }
                Method mSdof = class_getClassMethod(
                    rendererCls, NSSelectorFromString(@"prewarmCoreImageSDOFRenderingFilter"));
                if (mSdof) {
                    method_setImplementation(mSdof, (IMP)aston_noop_prewarm_sdof);
                    sdofOK = YES;
                }
            }

            Class devCls = NSClassFromString(@"BWFigCaptureDevice");
            if (devCls) {
                Method mDevInit = class_getInstanceMethod(
                    devCls, NSSelectorFromString(@"initWithFigCaptureDevice:deviceID:"));
                if (mDevInit) {
                    gOrigDeviceInit = (AstonDeviceInitIMP)method_setImplementation(
                        mDevInit, (IMP)aston_device_init_hook);
                    devInitOK = (gOrigDeviceInit != NULL);
                }
                Method mCopyStreams = class_getInstanceMethod(
                    devCls, NSSelectorFromString(@"copyStreamsWithPortTypes:error:"));
                if (mCopyStreams) {
                    gOrigCopyStreams = (AstonCopyStreamsIMP)method_setImplementation(
                        mCopyStreams, (IMP)aston_copy_streams_hook);
                    copyStreamsOK = (gOrigCopyStreams != NULL);
                }
            }

            Class streamCls = NSClassFromString(@"BWFigCaptureStream");
            Method setter = class_getInstanceMethod(streamCls, NSSelectorFromString(@"setProperty:value:"));
            if (setter && method_getNumberOfArguments(setter) == 4 &&
                method_getTypeEncoding(setter)[0] == 'i' &&
                class_getInstanceMethod(streamCls, @selector(uniqueID))) {
                gSetStreamProperty = (AstonStreamSetter)method_getImplementation(setter);
                if (gSetStreamProperty) method_setImplementation(setter, (IMP)aston_set_stream_property);
            }
            NSLog(@"[AstonCameraDevice] CMIO output adapter=%d", gSetStreamProperty != NULL);

            Class stitcherCls = NSClassFromString(@"BWPreviewStitcherNode");
            if (stitcherCls) {
                Method m = class_getInstanceMethod(
                    stitcherCls, NSSelectorFromString(@"renderSampleBuffer:forInput:"));
                const char *enc = m ? method_getTypeEncoding(m) : NULL;
                if (m && method_getNumberOfArguments(m) == 4 && enc && enc[0] == 'v') {
                    gOrigStitcherRender = (AstonRenderSampleIMP)method_setImplementation(
                        m, (IMP)aston_stitcher_render_hook);
                    stitcherOK = (gOrigStitcherRender != NULL);
                }
            }

            Class iqCls = NSClassFromString(@"BWImageQueueSinkNode");
            if (iqCls) {
                Method mRender = class_getInstanceMethod(
                    iqCls, NSSelectorFromString(@"renderSampleBuffer:forInput:"));
                const char *encRender = mRender ? method_getTypeEncoding(mRender) : NULL;
                if (mRender && method_getNumberOfArguments(mRender) == 4 && encRender && encRender[0] == 'v') {
                    gOrigImageQueueRender = (AstonRenderSampleIMP)method_setImplementation(
                        mRender, (IMP)aston_imagequeue_render_hook);
                    iqRenderOK = (gOrigImageQueueRender != NULL);
                }
                Method mBufId = class_getInstanceMethod(
                    iqCls, NSSelectorFromString(@"_bufferIDForSurface:"));
                const char *encBufId = mBufId ? method_getTypeEncoding(mBufId) : NULL;
                if (mBufId && method_getNumberOfArguments(mBufId) == 3 && encBufId) {
                    if (encBufId[0] == 'Q' || encBufId[0] == 'q' || encBufId[0] == 'L' || encBufId[0] == 'l') {
                        gOrigBufferID64 = (AstonBufferID64IMP)method_setImplementation(
                            mBufId, (IMP)aston_buffer_id64_hook);
                        bufIdOK = (gOrigBufferID64 != NULL);
                    } else if (encBufId[0] == 'I' || encBufId[0] == 'i') {
                        gOrigBufferID32 = (AstonBufferID32IMP)method_setImplementation(
                            mBufId, (IMP)aston_buffer_id32_hook);
                        bufIdOK = (gOrigBufferID32 != NULL);
                    }
                }
            }

            Class graphCls = NSClassFromString(@"BWGraph");
            if (graphCls) {
                Method mStop = class_getInstanceMethod(graphCls, NSSelectorFromString(@"stop:"));
                const char *encStop = mStop ? method_getTypeEncoding(mStop) : NULL;
                if (mStop && method_getNumberOfArguments(mStop) == 3 && encStop &&
                    (encStop[0] == 'B' || encStop[0] == 'c')) {
                    gOrigGraphStop = (AstonGraphStopIMP)method_setImplementation(
                        mStop, (IMP)aston_graph_stop_hook);
                    graphStopOK = (gOrigGraphStop != NULL);
                }
            }

            Class backingCls = NSClassFromString(@"FigCaptureSourceBacking");
            if (backingCls) {
                Method mBackingInit = class_getInstanceMethod(
                    backingCls,
                    NSSelectorFromString(@"initWithMediaType:attributes:cachedProperties:formats:missingFormatNames:synchronizedStreamUniqueIDs:unsynchronizedStreamUniqueIDs:"));
                if (mBackingInit) {
                    gOrigBackingInit = (AstonBackingInitIMP)method_setImplementation(
                        mBackingInit, (IMP)aston_backing_init_hook);
                    backingInitOK = (gOrigBackingInit != NULL);
                }
            }

            aston_trace(@"hooks scale=0x%x portrait=%d sdof=%d devInit=%d copyStreams=%d backingInit=%d stitch=%d iq=%d bufId=%d stop=%d",
                        scaling, portraitOK ? 1 : 0, sdofOK ? 1 : 0, devInitOK ? 1 : 0,
                        copyStreamsOK ? 1 : 0, backingInitOK ? 1 : 0,
                        stitcherOK ? 1 : 0, iqRenderOK ? 1 : 0, bufIdOK ? 1 : 0, graphStopOK ? 1 : 0);
        }
    });
}

__attribute__((constructor))
static void aston_camera_device_ctor(void) {
    aston_install_hooks();
}

__attribute__((visibility("default")))
int32_t ISPCaptureDeviceCreate(CFAllocatorRef allocator, CFDictionaryRef options, CFTypeRef *out) {
    (void)allocator;
    (void)options;
    if (!out) return -50;
    *out = NULL;
    aston_install_hooks();
    return DeviceUnavailable;
}
