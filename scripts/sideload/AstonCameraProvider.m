// SPDX-License-Identifier: MIT
// CMIO source for the three physical PJE110 sensors. Keep this job isolated
// from the USB service so a missing runtime API cannot break the viewfinder.
#import <Foundation/Foundation.h>
#import <AVFoundation/AVFoundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <IOSurface/IOSurfaceRef.h>
#import <objc/runtime.h>
#import <dlfcn.h>
#import <signal.h>
#import <unistd.h>
#include "AstonCameraIdentity.h"
#include "AstonCameraPipe.h"
#include "AstonCameraSurface.h"
#include "AstonCameraRecovery.h"
#include "AstonCameraGuard.h"
#include "AstonCameraFrame.h"

// CoreMediaIO is present on the target but absent from the iPhone SDK.
@interface NSObject (AstonCMIO)
- (instancetype)initWithSource:(id)source clientQueue:(dispatch_queue_t)queue;
- (instancetype)initWithLocalizedName:(NSString *)name deviceID:(NSUUID *)uuid source:(id)source;
- (instancetype)initWithLocalizedName:(NSString *)name streamID:(NSUUID *)uuid
                           direction:(NSInteger)direction clockType:(NSInteger)clock source:(id)source;
- (instancetype)initWithFormatDescription:(CMFormatDescriptionRef)desc maxFrameDuration:(CMTime)maxTime
                         minFrameDuration:(CMTime)minTime validFrameDurations:(NSArray *)durations;
- (BOOL)addDevice:(id)device error:(NSError **)outError;
- (BOOL)addStream:(id)stream error:(NSError **)outError;
+ (void)startServiceWithProvider:(id)provider;
- (void)sendSampleBuffer:(CMSampleBufferRef)buffer discontinuity:(NSUInteger)flags hostTimeInNanoseconds:(uint64_t)time;
- (NSString *)signingID;
- (NSArray *)streamingClients;
- (void)setManufacturer:(NSString *)name;
- (void)setModel:(NSString *)model;
- (void)setTransportType:(NSNumber *)transport;
- (void)setActiveFormatIndex:(NSNumber *)index;
- (NSNumber *)activeFormatIndex;
- (void)setFrameDuration:(NSDictionary *)time;
- (NSDictionary *)frameDuration;
+ (id)propertyStateWithValue:(id)value;
- (void)setPropertyState:(id)state forProperty:(NSString *)property;
@end

static NSString *const names[] = {nil, @"Aston 1x IMX890", @"Aston Front S5K3P9", @"Aston 0.6x IMX355"};
static BOOL report(NSString *file, NSDictionary *info) {
    NSData *data = [NSJSONSerialization dataWithJSONObject:info options:0 error:nil];
    return [data writeToFile:file atomically:YES];
}

static void stage(NSString *phase, unsigned mode, unsigned frames) {
    report(ASTON_PROVIDER_STATUS, @{@"phase":phase, @"mode":@(mode), @"frames":@(frames), @"pid":@(getpid())});
}

static void stageDetails(NSString *phase, unsigned mode, unsigned frames,
                         NSUInteger activeIndex, unsigned poolHits, unsigned poolWaits, uint32_t surfaceId,
                         unsigned failures, unsigned reconnects, unsigned clients,
                         int liveClients, int visible, unsigned starts, unsigned stops,
                         unsigned disconnects, unsigned seedRepairs, unsigned changes) {
    report(ASTON_PROVIDER_STATUS, @{
        @"phase": phase,
        @"mode": @(mode),
        @"frames": @(frames),
        @"pid": @(getpid()),
        @"activeIndex": @(activeIndex),
        @"poolHits": @(poolHits),
        @"poolWaits": @(poolWaits),
        @"surfaceId": @(surfaceId),
        @"failures": @(failures),
        @"reconnects": @(reconnects),
        @"clients": @(clients), @"streamingClients": @(liveClients), @"visible": @(visible),
        @"starts": @(starts), @"stops": @(stops), @"disconnects": @(disconnects),
        @"seedRepairs": @(seedRepairs), @"changes": @(changes),
    });
}

static NSString *symbol(const char *key) {
    NSString *__unsafe_unretained *ptr = (NSString *__unsafe_unretained *)dlsym(RTLD_DEFAULT, key);
    return ptr ? *ptr : nil;
}

static NSString *fourcc_str(FourCharCode code) {
    char c[5] = {
        (char)((code >> 24) & 0xff),
        (char)((code >> 16) & 0xff),
        (char)((code >> 8) & 0xff),
        (char)(code & 0xff),
        0,
    };
    return [NSString stringWithUTF8String:c] ?: @"????";
}

static CVReturn finishPreviewBuffer(size_t w, size_t h, OSType code, CVReturn rc, CVPixelBufferRef *result) {
    CVPixelBufferRef b = *result;
    if (!rc && b && CVPixelBufferGetIOSurface(b) && CVPixelBufferGetPixelFormatType(b) == code &&
        CVPixelBufferGetWidth(b) == w && CVPixelBufferGetHeight(b) == h &&
        CVPixelBufferGetPlaneCount(b) == 2 &&
        CVPixelBufferGetWidthOfPlane(b, 0) == w && CVPixelBufferGetHeightOfPlane(b, 0) == h &&
        CVPixelBufferGetWidthOfPlane(b, 1) == w / 2 && CVPixelBufferGetHeightOfPlane(b, 1) == h / 2 &&
        CVPixelBufferGetBytesPerRowOfPlane(b, 0) >= w && CVPixelBufferGetBytesPerRowOfPlane(b, 1) >= w) {
        IOSurfaceRef s = CVPixelBufferGetIOSurface(b);
        IOSurfaceSetValue(s, CFSTR("IOSurfaceYCbCrMatrix"), CFSTR("ITU_R_601_4"));
        IOSurfaceSetValue(s, CFSTR("IOSurfaceColorPrimaries"), CFSTR("ITU_R_709_2"));
        IOSurfaceSetValue(s, CFSTR("IOSurfaceTransferFunction"), CFSTR("ITU_R_709_2"));
        CVBufferSetAttachment(b, kCVImageBufferYCbCrMatrixKey, kCVImageBufferYCbCrMatrix_ITU_R_601_4,
                              kCVAttachmentMode_ShouldPropagate);
        CVBufferSetAttachment(b, kCVImageBufferColorPrimariesKey, kCVImageBufferColorPrimaries_ITU_R_709_2,
                              kCVAttachmentMode_ShouldPropagate);
        CVBufferSetAttachment(b, kCVImageBufferTransferFunctionKey, kCVImageBufferTransferFunction_ITU_R_709_2,
                              kCVAttachmentMode_ShouldPropagate);
        return kCVReturnSuccess;
    }
    if (b) CVPixelBufferRelease(b);
    *result = NULL;
    return rc ? rc : kCVReturnInvalidPixelBufferAttributes;
}

// CoreVideo's automatic IOSurface layout failed on the board before the
// first socket read. Describe both NV12 planes explicitly for interprocess
// delivery. Never pass a non-shareable heap buffer to CMIO.
static CVReturn createPreviewBuffer(size_t w, size_t h, OSType code, CVPixelBufferRef *result) {
    *result = NULL;
    AstonNV12Layout layout;
    if (!aston_nv12_layout(w, h, &layout)) return kCVReturnInvalidSize;
    NSArray *planes = @[
        @{(__bridge NSString *)kIOSurfacePlaneWidth:@(w),
          (__bridge NSString *)kIOSurfacePlaneHeight:@(h),
          (__bridge NSString *)kIOSurfacePlaneBytesPerElement:@1,
          (__bridge NSString *)kIOSurfacePlaneBytesPerRow:@(layout.row),
          (__bridge NSString *)kIOSurfacePlaneOffset:@0,
          (__bridge NSString *)kIOSurfacePlaneSize:@(layout.uvOffset)},
        @{(__bridge NSString *)kIOSurfacePlaneWidth:@(w / 2),
          (__bridge NSString *)kIOSurfacePlaneHeight:@(h / 2),
          (__bridge NSString *)kIOSurfacePlaneBytesPerElement:@2,
          (__bridge NSString *)kIOSurfacePlaneBytesPerRow:@(layout.row),
          (__bridge NSString *)kIOSurfacePlaneOffset:@(layout.uvOffset),
          (__bridge NSString *)kIOSurfacePlaneSize:@(layout.bytes - layout.uvOffset)}
    ];
    NSDictionary *spec = @{(__bridge NSString *)kIOSurfaceWidth:@(w),
                           (__bridge NSString *)kIOSurfaceHeight:@(h),
                           (__bridge NSString *)kIOSurfacePixelFormat:@(code),
                           (__bridge NSString *)kIOSurfacePlaneInfo:planes,
                           (__bridge NSString *)kIOSurfaceAllocSize:@(layout.bytes)};
    IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)spec);
    BOOL created = surface != NULL;
    CVReturn rc = kCVReturnAllocationFailed;
    if (surface) {
        rc = CVPixelBufferCreateWithIOSurface(NULL, surface, NULL, result);
        CFRelease(surface);
    }
    if (rc || !*result) {
        NSLog(@"[AstonCamera] NV12 surface=%d wrap=%d", created, rc);
        if (*result) { CVPixelBufferRelease(*result); *result = NULL; }
        NSDictionary *attrs = @{(__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey:@{}};
        rc = CVPixelBufferCreate(NULL, w, h, code, (__bridge CFDictionaryRef)attrs, result);
    }
    return finishPreviewBuffer(w, h, code, rc, result);
}

// Test allocation and CPU mapping without powering a sensor or saving pixels.
static NSArray *probeBuffers(void) {
    NSMutableArray *checks = [NSMutableArray array];
    for (unsigned mode = 1; mode < ASTON_CAM_MODE_COUNT; ++mode) {
        AstonCamStartReq raw;
        if (!aston_cam_layout(mode, &raw)) continue;
        for (NSNumber *sub in @[@(kCVPixelFormatType_420YpCbCr8BiPlanarFullRange),
                                @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange)]) {
            CVPixelBufferRef pixels = NULL;
            CVReturn rc = createPreviewBuffer(raw.width / 4, raw.height / 4, sub.unsignedIntValue, &pixels);
            if (!rc) {
                rc = CVPixelBufferLockBaseAddress(pixels, 0);
                if (!rc) {
                    BOOL mapped = CVPixelBufferGetBaseAddressOfPlane(pixels, 0) &&
                                  CVPixelBufferGetBaseAddressOfPlane(pixels, 1);
                    rc = CVPixelBufferUnlockBaseAddress(pixels, 0);
                    if (!mapped) rc = kCVReturnAllocationFailed;
                }
                CVPixelBufferRelease(pixels);
            }
            [checks addObject:@{@"mode":@(mode), @"type":fourcc_str(sub.unsignedIntValue), @"rc":@(rc)}];
        }
    }
    return checks;
}

// Run as a separate, short-lived process. Device discovery never opens a stream.
static int discover(void) {
    alarm(12);
    report(ASTON_DISCOVERY_STATUS, @{@"phase":@"enumerating"});
    NSMutableArray *types = [NSMutableArray arrayWithObjects:AVCaptureDeviceTypeBuiltInWideAngleCamera,
                             AVCaptureDeviceTypeBuiltInUltraWideCamera, nil];
    NSString *external = symbol("AVCaptureDeviceTypeExternal");
    if (external) [types addObject:external];
    NSArray<AVCaptureDevice *> *devices = [AVCaptureDeviceDiscoverySession
        discoverySessionWithDeviceTypes:types mediaType:AVMediaTypeVideo
        position:AVCaptureDevicePositionUnspecified].devices;
    NSMutableArray *found = [NSMutableArray array];
    NSMutableArray *roles = [NSMutableArray array];
    for (AVCaptureDevice *dev in devices) {
        NSString *uid = dev.uniqueID ?: @"";
        NSString *dtype = dev.deviceType ?: @"";
        NSMutableOrderedSet *subs = [NSMutableOrderedSet orderedSet];
        for (AVCaptureDeviceFormat *fmt in dev.formats) {
            if (fmt.formatDescription) {
                [subs addObject:fourcc_str(CMFormatDescriptionGetMediaSubType(fmt.formatDescription))];
            }
        }
        [roles addObject:@{
            @"uniqueID":uid,
            @"name":dev.localizedName ?: @"",
            @"position":@(dev.position),
            @"type":dtype,
            @"formats":@(dev.formats.count),
            @"subtypes":subs.array ?: @[],
            @"photoPreset":@([dev supportsAVCaptureSessionPreset:AVCaptureSessionPresetPhoto]),
        }];
        if (dev.position == AVCaptureDevicePositionBack && [dtype isEqual:AVCaptureDeviceTypeBuiltInWideAngleCamera]) {
            [found addObject:@{@"mode":@(ASTON_CAM_MODE_IMX890), @"role":@"builtin-wide",
                               @"position":@(dev.position), @"type":dtype, @"uniqueID":uid}];
        } else if (dev.position == AVCaptureDevicePositionFront && [dtype isEqual:AVCaptureDeviceTypeBuiltInWideAngleCamera]) {
            [found addObject:@{@"mode":@(ASTON_CAM_MODE_S5K3P9), @"role":@"builtin-front",
                               @"position":@(dev.position), @"type":dtype, @"uniqueID":uid}];
        } else if (dev.position == AVCaptureDevicePositionBack && [dtype isEqual:AVCaptureDeviceTypeBuiltInUltraWideCamera]) {
            [found addObject:@{@"mode":@(ASTON_CAM_MODE_IMX355), @"role":@"builtin-ultrawide",
                               @"position":@(dev.position), @"type":dtype, @"uniqueID":uid}];
        } else {
            for (unsigned i = 1; i < ASTON_CAM_MODE_COUNT; ++i) {
                if ([uid rangeOfString:aston_camera_id(i, 0).UUIDString options:NSCaseInsensitiveSearch].location != NSNotFound) {
                    [found addObject:@{@"mode":@(i), @"role":@"cmio-uuid",
                                       @"position":@(dev.position), @"type":dtype, @"uniqueID":uid}];
                }
            }
        }
    }
    return report(ASTON_DISCOVERY_STATUS, @{@"phase":@"complete", @"buffers":probeBuffers(), @"count":@(devices.count),
                                           @"matched":found, @"roles":roles, @"external":@(external != nil)}) ? 0 : 1;
}

static NSSet *keys(NSArray<NSString *> *suffixes) {
    NSMutableSet *set = [NSMutableSet set];
    for (NSString *suffix in suffixes) {
        NSString *key = symbol([@"CMIOExtensionProperty" stringByAppendingString:suffix].UTF8String);
        if (key) [set addObject:key];
    }
    return set;
}

static void property(NSObject *target, const char *name, id value) {
    NSString *key = symbol(name);
    Class state = NSClassFromString(@"CMIOExtensionPropertyState");
    if (key && value && [state respondsToSelector:@selector(propertyStateWithValue:)] &&
        [target respondsToSelector:@selector(setPropertyState:forProperty:)]) {
        [target setPropertyState:[state propertyStateWithValue:value] forProperty:key];
    }
}

static CMTime min_duration(void) { return CMTimeMake(1, 30); }
static CMTime max_duration(void) { return CMTimeMake(1, 1); }
enum { kDeliveryFPS = 15 };
static CMTime delivery_duration(void) { return CMTimeMake(1, kDeliveryFPS); }

static inline uint8_t clamp_u8(int v) {
    return (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
}

// The camera daemon can keep a CMIO subscription open after the stock
// viewfinder closes. Observe only whether that app is visible and retain
// no application identifiers. Never infer background from a failed lookup.
static int stockCameraVisible(void) {
    typedef CFStringRef (*CopyFrontApp)(void);
    static CopyFrontApp copyFront;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        void *lib = dlopen("/System/Library/PrivateFrameworks/SpringBoardServices.framework/SpringBoardServices",
                           RTLD_LAZY | RTLD_LOCAL);
        if (lib) copyFront = (CopyFrontApp)dlsym(lib, "SBSCopyFrontmostApplicationDisplayIdentifier");
    });
    if (!copyFront) return -1;
    CFStringRef front = copyFront();
    if (!front) return -1;
    int visible = CFEqual(front, CFSTR("com.apple.camera")) ? 1 : 0;
    CFRelease(front);
    return visible;
}

@protocol AstonClientObserver
- (void)clientDidDisconnect;
@end

@interface CameraSource : NSObject
@property(nonatomic, strong) NSMutableArray *sources;
@property(nonatomic, strong) NSObject *provider;
@end
@implementation CameraSource
- (BOOL)connectClient:(id)client error:(NSError **)error {
    (void)client; (void)error;
    stage(@"connected", 0, 0);
    return YES;
}
- (void)disconnectClient:(id)client {
    (void)client;
    // A provider disconnect is not a stop for every stream.
    for (id source in _sources) {
        if ([source conformsToProtocol:@protocol(AstonClientObserver)])
            [(id<AstonClientObserver>)source clientDidDisconnect];
    }
}
- (NSSet *)availableProperties { return keys(@[@"ProviderManufacturer"]); }
- (id)providerPropertiesForProperties:(NSSet *)props error:(NSError **)error {
    (void)props; (void)error;
    NSObject *result = [[NSClassFromString(@"CMIOExtensionProviderProperties") alloc] initWithDictionary:@{}];
    [result setManufacturer:@"UniXNU"];
    return result;
}
- (BOOL)setProviderProperties:(id)properties error:(NSError **)error {
    (void)properties; (void)error; return YES;
}
@end

@interface DeviceSource : NSObject
@property(nonatomic) unsigned mode;
@property(nonatomic, strong) NSObject *device;
@end
@implementation DeviceSource
- (NSSet *)availableProperties { return keys(@[@"DeviceModel", @"DeviceTransportType", @"DeviceNameNonLocalized"]); }
- (id)devicePropertiesForProperties:(NSSet *)props error:(NSError **)error {
    (void)props; (void)error;
    NSObject *result = [[NSClassFromString(@"CMIOExtensionDeviceProperties") alloc] initWithDictionary:@{}];
    [result setModel:names[_mode]];
    property(result, "CMIOExtensionPropertyDeviceNameNonLocalized", aston_camera_port(_mode));
    [result setTransportType:@(0x76697274)]; // 'virt'
    return result;
}
- (BOOL)setDeviceProperties:(id)properties error:(NSError **)error {
    (void)properties; (void)error; return YES;
}
@end

static BOOL readExactBytes(int fd, uint8_t *dst, size_t total) {
    size_t offset = 0;
    while (offset < total) {
        ssize_t n = read(fd, dst + offset, total - offset);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return NO;
        offset += (size_t)n;
    }
    return YES;
}

static BOOL receiveBiPlanarNV12(int fd, uint8_t *bgraScratch, size_t scratchLen,
                                CVPixelBufferRef pixels, BOOL videoRange, uint32_t *luma, unsigned *repairs) {
    size_t w = CVPixelBufferGetWidth(pixels);
    size_t h = CVPixelBufferGetHeight(pixels);
    size_t needed = w * h * 4;
    if (!bgraScratch || scratchLen < needed || (w & 1) || (h & 1)) return NO;

    const uint8_t request = ASTON_FRAME_REQUEST;
    if (write(fd, &request, 1) != 1 || !readExactBytes(fd, bgraScratch, needed)) return NO;
    IOSurfaceRef surface = CVPixelBufferGetIOSurface(pixels);
    uint32_t before = surface ? IOSurfaceGetSeed(surface) : 0;
    if (CVPixelBufferLockBaseAddress(pixels, 0)) return NO;

    uint8_t *yBase = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pixels, 0);
    uint8_t *uvBase = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pixels, 1);
    size_t yStride = CVPixelBufferGetBytesPerRowOfPlane(pixels, 0);
    size_t uvStride = CVPixelBufferGetBytesPerRowOfPlane(pixels, 1);
    BOOL ok = (CVPixelBufferGetPlaneCount(pixels) >= 2 &&
               yBase != NULL && uvBase != NULL && yStride >= w && uvStride >= w);

    if (ok) {
        const size_t srcStride = w * 4;
        for (size_t y = 0; y < h; y += 2) {
            const uint8_t *s0 = bgraScratch + y * srcStride;
            const uint8_t *s1 = s0 + srcStride;
            uint8_t *y0 = yBase + y * yStride;
            uint8_t *y1 = y0 + yStride;
            uint8_t *uv = uvBase + (y >> 1) * uvStride;

            if (!videoRange) {
                for (size_t x = 0; x < w; x += 2) {
                    const size_t o0 = x * 4, o1 = o0 + 4;
                    int b00 = s0[o0 + 0], g00 = s0[o0 + 1], r00 = s0[o0 + 2];
                    int b01 = s0[o1 + 0], g01 = s0[o1 + 1], r01 = s0[o1 + 2];
                    int b10 = s1[o0 + 0], g10 = s1[o0 + 1], r10 = s1[o0 + 2];
                    int b11 = s1[o1 + 0], g11 = s1[o1 + 1], r11 = s1[o1 + 2];

                    y0[x]     = clamp_u8((77 * r00 + 150 * g00 + 29 * b00 + 128) >> 8);
                    y0[x + 1] = clamp_u8((77 * r01 + 150 * g01 + 29 * b01 + 128) >> 8);
                    y1[x]     = clamp_u8((77 * r10 + 150 * g10 + 29 * b10 + 128) >> 8);
                    y1[x + 1] = clamp_u8((77 * r11 + 150 * g11 + 29 * b11 + 128) >> 8);

                    int rAvg = (r00 + r01 + r10 + r11 + 2) >> 2;
                    int gAvg = (g00 + g01 + g10 + g11 + 2) >> 2;
                    int bAvg = (b00 + b01 + b10 + b11 + 2) >> 2;
                    uv[x]     = clamp_u8(((-43 * rAvg - 85 * gAvg + 128 * bAvg + 128) >> 8) + 128);
                    uv[x + 1] = clamp_u8(((128 * rAvg - 107 * gAvg - 21 * bAvg + 128) >> 8) + 128);
                }
            } else {
                for (size_t x = 0; x < w; x += 2) {
                    const size_t o0 = x * 4, o1 = o0 + 4;
                    int b00 = s0[o0 + 0], g00 = s0[o0 + 1], r00 = s0[o0 + 2];
                    int b01 = s0[o1 + 0], g01 = s0[o1 + 1], r01 = s0[o1 + 2];
                    int b10 = s1[o0 + 0], g10 = s1[o0 + 1], r10 = s1[o0 + 2];
                    int b11 = s1[o1 + 0], g11 = s1[o1 + 1], r11 = s1[o1 + 2];

                    y0[x]     = clamp_u8(((66 * r00 + 129 * g00 + 25 * b00 + 128) >> 8) + 16);
                    y0[x + 1] = clamp_u8(((66 * r01 + 129 * g01 + 25 * b01 + 128) >> 8) + 16);
                    y1[x]     = clamp_u8(((66 * r10 + 129 * g10 + 25 * b10 + 128) >> 8) + 16);
                    y1[x + 1] = clamp_u8(((66 * r11 + 129 * g11 + 25 * b11 + 128) >> 8) + 16);

                    int rAvg = (r00 + r01 + r10 + r11 + 2) >> 2;
                    int gAvg = (g00 + g01 + g10 + g11 + 2) >> 2;
                    int bAvg = (b00 + b01 + b10 + b11 + 2) >> 2;
                    uv[x]     = clamp_u8(((-38 * rAvg - 74 * gAvg + 112 * bAvg + 128) >> 8) + 128);
                    uv[x + 1] = clamp_u8(((112 * rAvg - 94 * gAvg - 18 * bAvg + 128) >> 8) + 128);
                }
            }
        }
    }

    if (ok) *luma = aston_luma_grid(yBase, w, h, yStride);
    if (CVPixelBufferUnlockBaseAddress(pixels, 0)) return NO;
    // The Adreno importer invalidates a cached plane on an IOSurface seed
    // change. Publish a completed CPU write if the CV wrapper did not.
    if (ok && surface && IOSurfaceGetSeed(surface) == before &&
        IOSurfaceLock(surface, 0, NULL) == 0) {
        if (!IOSurfaceUnlock(surface, 0, NULL) && IOSurfaceGetSeed(surface) != before) ++*repairs;
    }
    return ok;
}

enum { kAstonPoolSize = 12 };

@interface StreamSource : NSObject <AstonClientObserver> {
    CMVideoFormatDescriptionRef _desc[2];
    CMVideoFormatDescriptionRef _bufDesc[2];
    // Retaining a CVPixelBuffer also pins its surface in use. Keep only
    // the surface between sends. Each sample owns its own wrapper.
    IOSurfaceRef _pool[2][kAstonPoolSize];
    unsigned _poolCursor[2];
    unsigned _poolHits, _poolWaits;
    unsigned _failures, _reconnects, _failureStreak, _skipTicks;
    uint32_t _lastSurfaceId;
    NSMutableData *_bgraScratch;
    _Atomic(NSUInteger) _activeIndex;
    CMTime _frameDuration;
    int _fd;
    unsigned _mode, _frames, _clients;
    unsigned _starts, _stops, _disconnects, _generation, _pollTicks;
    unsigned _seedRepairs, _changes;
    uint32_t _lastLuma;
    BOOL _polling;
    int _liveClients, _visible;
    AstonStreamGuard _guard;
    dispatch_queue_t _worker;
    dispatch_source_t _timer;
}
@property(nonatomic, strong) NSObject *stream;
@property(nonatomic, strong) NSArray *formats;
@end

@implementation StreamSource
- (instancetype)initWithMode:(unsigned)mode {
    self = [super init];
    if (!self) return nil;
    _mode = mode;
    _fd = -1;
    _activeIndex = 0;
    _frameDuration = delivery_duration();
    _worker = dispatch_queue_create("org.unixnu.camera.frames", DISPATCH_QUEUE_SERIAL);
    AstonCamStartReq raw;
    if (!aston_cam_layout(mode, &raw) || mode == 0) return nil;

    int32_t w = (int32_t)(raw.width / 4u);
    int32_t h = (int32_t)(raw.height / 4u);
    const OSType pixTypes[2] = {
        kCVPixelFormatType_420YpCbCr8BiPlanarFullRange,   // '420f' (Photo preset on built-in cameras)
        kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,  // '420v' (Video presets on built-in cameras)
    };
    NSMutableArray *list = [NSMutableArray arrayWithCapacity:2];
    Class fmtCls = NSClassFromString(@"CMIOExtensionStreamFormat");
    for (unsigned i = 0; i < 2; ++i) {
        NSDictionary *ext = @{
            (__bridge NSString *)kCMFormatDescriptionExtension_YCbCrMatrix:
                (__bridge NSString *)kCMFormatDescriptionYCbCrMatrix_ITU_R_601_4,
            (__bridge NSString *)kCMFormatDescriptionExtension_ColorPrimaries:
                (__bridge NSString *)kCMFormatDescriptionColorPrimaries_ITU_R_709_2,
            (__bridge NSString *)kCMFormatDescriptionExtension_TransferFunction:
                (__bridge NSString *)kCMFormatDescriptionTransferFunction_ITU_R_709_2,
            (__bridge NSString *)kCMFormatDescriptionExtension_FullRangeVideo: @(i == 0),
        };
        if (CMVideoFormatDescriptionCreate(NULL, pixTypes[i], w, h, (__bridge CFDictionaryRef)ext, &_desc[i]) ||
            !_desc[i]) {
            return nil;
        }
        id fmt = [[fmtCls alloc] initWithFormatDescription:_desc[i]
                                          maxFrameDuration:max_duration()
                                          minFrameDuration:min_duration()
                                       validFrameDurations:nil];
        if (!fmt) {
            fmt = [[fmtCls alloc] initWithFormatDescription:_desc[i]
                                           maxFrameDuration:delivery_duration()
                                           minFrameDuration:delivery_duration()
                                        validFrameDurations:nil];
        }
        if (!fmt) return nil;
        [list addObject:fmt];
    }
    _bgraScratch = [NSMutableData dataWithLength:(NSUInteger)w * (NSUInteger)h * 4u];
    if (!_bgraScratch) return nil;
    _formats = [list copy];
    return self;
}
- (void)releasePools {
    for (unsigned i = 0; i < 2; ++i) {
        for (unsigned j = 0; j < kAstonPoolSize; ++j) {
            if (_pool[i][j]) {
                CFRelease(_pool[i][j]);
                _pool[i][j] = NULL;
            }
        }
        _poolCursor[i] = 0;
        if (_bufDesc[i]) {
            CFRelease(_bufDesc[i]);
            _bufDesc[i] = NULL;
        }
    }
    _poolHits = 0;
    _poolWaits = 0;
    _lastSurfaceId = 0;
}
- (void)dealloc {
    [self releasePools];
    for (unsigned i = 0; i < 2; ++i) {
        if (_desc[i]) CFRelease(_desc[i]);
    }
}
- (NSSet *)availableProperties {
    return keys(@[@"StreamActiveFormatIndex", @"StreamFrameDuration", @"StreamPosition",
                  @"StreamDeviceHasWideCamera", @"StreamDeviceHasUltraWideCamera"]);
}
- (id)streamPropertiesForProperties:(NSSet *)props error:(NSError **)error {
    (void)props; (void)error;
    NSObject *result = [[NSClassFromString(@"CMIOExtensionStreamProperties") alloc] initWithDictionary:@{}];
    [result setActiveFormatIndex:@((NSUInteger)_activeIndex)];
    property(result, "CMIOExtensionPropertyStreamPosition",
             @(_mode == ASTON_CAM_MODE_S5K3P9 ? AVCaptureDevicePositionFront : AVCaptureDevicePositionBack));
    property(result, "CMIOExtensionPropertyStreamDeviceHasWideCamera", @(_mode != ASTON_CAM_MODE_IMX355));
    property(result, "CMIOExtensionPropertyStreamDeviceHasUltraWideCamera", @(_mode == ASTON_CAM_MODE_IMX355));
    [result setFrameDuration:CFBridgingRelease(CMTimeCopyAsDictionary(_frameDuration, NULL))];
    return result;
}
- (BOOL)setStreamProperties:(NSObject *)props error:(NSError **)error {
    NSNumber *idx = [props respondsToSelector:@selector(activeFormatIndex)] ? props.activeFormatIndex : nil;
    if (idx != nil) {
        NSUInteger v = idx.unsignedIntegerValue;
        if (v >= _formats.count) {
            if (error) *error = [NSError errorWithDomain:NSPOSIXErrorDomain code:EINVAL userInfo:nil];
            return NO;
        }
        _activeIndex = v;
    }
    NSDictionary *fdDict = [props respondsToSelector:@selector(frameDuration)] ? props.frameDuration : nil;
    if ([fdDict isKindOfClass:[NSDictionary class]]) {
        CMTime t = CMTimeMakeFromDictionary((__bridge CFDictionaryRef)fdDict);
        if (CMTIME_IS_NUMERIC(t) && t.value > 0 && t.timescale > 0) {
            _frameDuration = t;
        }
    }
    return YES;
}
- (BOOL)authorizedToStartStreamForClient:(NSObject *)client {
    NSString *signer = [client respondsToSelector:@selector(signingID)] ? client.signingID : nil;
    BOOL allowed = [signer isEqual:@"com.apple.camera"] || [signer isEqual:@"com.apple.cameracaptured"] ||
                   [signer isEqual:@"com.apple.mediaserverd"];
    if (!allowed) stage(@"client-denied", _mode, 0);
    return allowed;
}
- (CVPixelBufferRef)acquirePooledBuffer:(NSUInteger)idx
                                   width:(size_t)w
                                  height:(size_t)h
                                  format:(OSType)pixFmt
                                errorOut:(CVReturn *)errOut {
    if (errOut) *errOut = kCVReturnSuccess;
    unsigned start = _poolCursor[idx] % kAstonPoolSize;
    for (unsigned step = 0; step < kAstonPoolSize; ++step) {
        unsigned slot = (start + step) % kAstonPoolSize;
        IOSurfaceRef surf = _pool[idx][slot];
        if (surf && IOSurfaceIsInUse(surf)) continue;
        CVPixelBufferRef buf = NULL;
        CVReturn rc;
        if (surf) {
            rc = CVPixelBufferCreateWithIOSurface(NULL, surf, NULL, &buf);
            rc = finishPreviewBuffer(w, h, pixFmt, rc, &buf);
            if (!rc) ++_poolHits;
        } else {
            rc = createPreviewBuffer(w, h, pixFmt, &buf);
            if (!rc) _pool[idx][slot] = (IOSurfaceRef)CFRetain(CVPixelBufferGetIOSurface(buf));
        }
        if (rc) {
            if (errOut) *errOut = rc;
            return NULL;
        }
        _poolCursor[idx] = (slot + 1u) % kAstonPoolSize;
        return buf;
    }
    // Every owner is still reading. Never cycle into a busy surface.
    ++_poolWaits;
    if (errOut) *errOut = kCVReturnWouldExceedAllocationThreshold;
    return NULL;
}
- (void)reportPhase:(NSString *)phase index:(NSUInteger)idx {
    stageDetails(phase, _mode, _frames, idx, _poolHits, _poolWaits, _lastSurfaceId,
                 _failures, _reconnects, _clients, _liveClients, _visible, _starts,
                 _stops, _disconnects, _seedRepairs, _changes);
}
- (BOOL)deliver {
    NSUInteger idx = _activeIndex;
    if (idx >= 2) idx = 0;
    BOOL videoRange = (idx == 1);
    OSType pixFmt = videoRange
        ? kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange
        : kCVPixelFormatType_420YpCbCr8BiPlanarFullRange;
    CMVideoDimensions dims = CMVideoFormatDescriptionGetDimensions(_desc[idx]);
    CVReturn rc = kCVReturnSuccess;
    CVPixelBufferRef pixels = [self acquirePooledBuffer:idx
                                                  width:(size_t)dims.width
                                                 height:(size_t)dims.height
                                                 format:pixFmt
                                               errorOut:&rc];
    if (!pixels) {
        if (rc == kCVReturnWouldExceedAllocationThreshold) {
            if (_poolWaits == 1 || _poolWaits % 50 == 0) [self reportPhase:@"pool-busy" index:idx];
            return YES;
        }
        NSLog(@"[AstonCamera] NV12 allocation failed mode=%u rc=%d", _mode, rc);
        [self reportPhase:@"surface-failed" index:idx];
        return NO;
    }
    IOSurfaceRef surf = CVPixelBufferGetIOSurface(pixels);
    if (surf) _lastSurfaceId = IOSurfaceGetID(surf);
    CMSampleBufferRef sample = NULL;
    BOOL sent = NO;
    uint32_t luma = 0;
    if (receiveBiPlanarNV12(_fd, (uint8_t *)_bgraScratch.mutableBytes, _bgraScratch.length,
                            pixels, videoRange, &luma, &_seedRepairs)) {
        if (_frames && luma != _lastLuma) ++_changes;
        _lastLuma = luma;
        if (!_bufDesc[idx]) {
            CMVideoFormatDescriptionRef created = NULL;
            if (!CMVideoFormatDescriptionCreateForImageBuffer(NULL, pixels, &created) && created) {
                _bufDesc[idx] = created;
            }
        }
        CMVideoFormatDescriptionRef useDesc = _bufDesc[idx] ? _bufDesc[idx] : _desc[idx];
        CMTime now = CMClockGetTime(CMClockGetHostTimeClock());
        CMSampleTimingInfo timing = {delivery_duration(), now, kCMTimeInvalid};
        OSStatus sampleRC = CMSampleBufferCreateReadyWithImageBuffer(NULL, pixels, useDesc, &timing, &sample);
        if (!sampleRC && sample) {
            CMTime ns = CMTimeConvertScale(now, NSEC_PER_SEC, kCMTimeRoundingMethod_Default);
            [_stream sendSampleBuffer:sample discontinuity:0 hostTimeInNanoseconds:ns.value];
            sent = YES;
            ++_frames;
            BOOL recovered = _failureStreak != 0;
            _failureStreak = 0;
            if (_frames == 1 || _frames % 30 == 0 || recovered) {
                [self reportPhase:@"streaming" index:idx];
            }
        } else {
            NSLog(@"[AstonCamera] NV12 sample failed mode=%u rc=%d", _mode, (int)sampleRC);
            [self reportPhase:@"sample-failed" index:idx];
        }
    } else {
        [self reportPhase:@"pixels-failed" index:idx];
    }
    CVPixelBufferRelease(pixels);
    if (sample) CFRelease(sample);
    return sent;
}
- (BOOL)openOnWorker {
    struct sockaddr_un addr = aston_pipe_addr();
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return NO;
    aston_pipe_timeout(fd);
    uint8_t mode = _mode, ack = 0;
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) || write(fd, &mode, 1) != 1 ||
        !readExactBytes(fd, &ack, 1) || ack != mode) {
        close(fd);
        return NO;
    }
    _fd = fd;
    return YES;
}
- (void)closeOnWorker {
    ++_generation;
    if (_timer) { dispatch_source_cancel(_timer); _timer = nil; }
    if (_fd >= 0) { close(_fd); _fd = -1; }
    [self releasePools];
    _clients = 0;
    _polling = NO;
}
- (void)pollClientsOnWorker {
    if (_polling || !_clients || ![_stream respondsToSelector:@selector(streamingClients)]) return;
    _polling = YES;
    unsigned generation = _generation;
    // CMIO can synchronously call start/stop. Never wait for its client
    // queue or SpringBoard from the serial frame worker.
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        @autoreleasepool {
            NSArray *clients = self->_stream.streamingClients;
            int live = [clients isKindOfClass:[NSArray class]] ? (int)clients.count : -1;
            int visible = live > 0 ? stockCameraVisible() : -1;
            dispatch_async(self->_worker, ^{
                if (generation != self->_generation || !self->_clients) return;
                self->_polling = NO;
                self->_liveClients = live;
                self->_visible = visible;
                int action = aston_camera_poll(&self->_guard, live, visible);
                if (action == AstonClose) {
                    [self closeOnWorker];
                    [self reportPhase:@"disconnected" index:self->_activeIndex];
                } else if (action == AstonPause) {
                    if (self->_fd >= 0) { close(self->_fd); self->_fd = -1; }
                    [self reportPhase:@"background" index:self->_activeIndex];
                } else if (action == AstonResume) {
                    self->_skipTicks = 0;
                    [self reportPhase:@"resuming" index:self->_activeIndex];
                }
            });
        }
    });
}
- (void)clientDidDisconnect {
    dispatch_async(_worker, ^{
        ++self->_disconnects;
        if (self->_clients) self->_pollTicks = 0;
    });
}
- (void)tickOnWorker {
    if (!_clients) return;
    if (!_pollTicks) {
        [self pollClientsOnWorker];
        _pollTicks = kDeliveryFPS / 2;
    } else {
        --_pollTicks;
    }
    if (_guard.paused) return;
    if (_skipTicks) { --_skipTicks; return; }
    if (_fd < 0) {
        if ([self openOnWorker]) ++_reconnects;
        else [self reportPhase:@"reconnect-failed" index:_activeIndex];
    }
    if (_fd >= 0 && [self deliver]) return;
    // A short read loses framing. Reopen on this same serial timer while
    // CMIO still has clients. A stop cancels both delivery and retries.
    if (_fd >= 0) { close(_fd); _fd = -1; }
    ++_failures;
    _skipTicks = aston_camera_retry_ticks(++_failureStreak);
}
- (BOOL)startStreamAndReturnError:(NSError **)error {
    __block BOOL ok = NO;
    dispatch_sync(_worker, ^{
        ++self->_starts;
        if (self->_clients) { self->_clients++; ok = YES; return; }
        if (![self openOnWorker]) {
            stage(@"start-failed", self->_mode, 0);
            return;
        }
        self->_frames = 0;
        self->_clients = 1;
        ++self->_generation;
        self->_guard = (AstonStreamGuard){0};
        self->_liveClients = self->_visible = -1;
        self->_pollTicks = self->_seedRepairs = self->_changes = self->_lastLuma = 0;
        self->_failures = self->_reconnects = self->_skipTicks = self->_failureStreak = 0;
        self->_timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, self->_worker);
        dispatch_source_set_timer(self->_timer, DISPATCH_TIME_NOW, NSEC_PER_SEC/kDeliveryFPS, NSEC_PER_MSEC);
        dispatch_source_set_event_handler(self->_timer, ^{
            @autoreleasepool {
                [self tickOnWorker];
            }
        });
        dispatch_resume(self->_timer);
        ok = YES;
    });
    if (!ok && error) *error = [NSError errorWithDomain:NSPOSIXErrorDomain code:EBUSY userInfo:nil];
    return ok;
}
- (BOOL)stopStreamAndReturnError:(NSError **)error {
    (void)error;
    dispatch_sync(_worker, ^{
        ++self->_stops;
        if (self->_clients && --self->_clients == 0) {
            [self closeOnWorker];
            [self reportPhase:@"stopped" index:self->_activeIndex];
        }
    });
    return YES;
}
@end

static CameraSource *root;
static int serve(void) {
    stage(@"loading", 0, 0);
    if (!dlopen("/System/Library/Frameworks/CoreMediaIO.framework/CoreMediaIO", RTLD_NOW | RTLD_GLOBAL))
        return 2;
    NSArray *classes = @[CameraSource.class, DeviceSource.class, StreamSource.class];
    unsigned i = 0;
    for (NSString *name in @[@"CMIOExtensionProviderSource", @"CMIOExtensionDeviceSource",
                              @"CMIOExtensionStreamSource"]) {
        Protocol *protocol = NSProtocolFromString(name);
        if (protocol) class_addProtocol(classes[i], protocol);
        ++i;
    }
    root = [CameraSource new];
    root.sources = [NSMutableArray array];
    root.provider = [[NSClassFromString(@"CMIOExtensionProvider") alloc] initWithSource:root clientQueue:nil];
    if (!root.provider) return 3;
    for (unsigned mode = 1; mode < ASTON_CAM_MODE_COUNT; ++mode) {
        stage(@"adding", mode, 0);
        DeviceSource *d = [DeviceSource new];
        d.mode = mode;
        d.device = [[NSClassFromString(@"CMIOExtensionDevice") alloc] initWithLocalizedName:names[mode]
                       deviceID:aston_camera_id(mode, 0) source:d];
        StreamSource *s = [[StreamSource alloc] initWithMode:mode];
        s.stream = [[NSClassFromString(@"CMIOExtensionStream") alloc] initWithLocalizedName:names[mode]
                       streamID:aston_camera_id(mode, 1) direction:0 clockType:0 source:s];
        if (!d.device || !s.stream || ![d.device addStream:s.stream error:nil] ||
            ![root.provider addDevice:d.device error:nil]) return 4;
        [root.sources addObjectsFromArray:@[d, s]];
    }
    stage(@"starting-service", 0, 0);
    [root.provider.class startServiceWithProvider:root.provider];
    stage(@"serving", 0, 0);
    CFRunLoopRun();
    return 0;
}

int main(int argc, const char **argv) {
    @autoreleasepool {
        signal(SIGPIPE, SIG_IGN);
        BOOL probe = argc == 2 && strcmp(argv[1], "--discover") == 0;
        @try {
            return probe ? discover() : serve();
        } @catch (NSException *exception) {
            report(probe ? ASTON_DISCOVERY_STATUS : ASTON_PROVIDER_STATUS,
                   @{@"phase":@"exception", @"name":exception.name});
            return 5;
        }
    }
}
