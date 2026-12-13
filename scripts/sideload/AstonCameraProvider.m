// SPDX-License-Identifier: MIT
// CMIO source for the three physical PJE110 sensors. Keep this job isolated
// from the USB service so a missing runtime API cannot break the viewfinder.
#import <Foundation/Foundation.h>
#import <AVFoundation/AVFoundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <objc/runtime.h>
#import <dlfcn.h>
#import <signal.h>
#import <unistd.h>
#include "AstonCameraIdentity.h"
#include "AstonCameraPipe.h"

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
- (void)setManufacturer:(NSString *)name;
- (void)setModel:(NSString *)model;
- (void)setTransportType:(NSNumber *)transport;
- (void)setActiveFormatIndex:(NSNumber *)index;
- (NSNumber *)activeFormatIndex;
- (void)setFrameDuration:(NSDictionary *)time;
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

static NSString *symbol(const char *key) {
    NSString *__unsafe_unretained *ptr = (NSString *__unsafe_unretained *)dlsym(RTLD_DEFAULT, key);
    return ptr ? *ptr : nil;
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
        [roles addObject:@{@"uniqueID":uid, @"name":dev.localizedName ?: @"",
                           @"position":@(dev.position), @"type":dtype, @"formats":@(dev.formats.count)}];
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
    return report(ASTON_DISCOVERY_STATUS, @{@"phase":@"complete", @"count":@(devices.count),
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

static CMTime duration(void) { return CMTimeMake(1, 10); }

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
- (void)disconnectClient:(id)client { (void)client; }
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

static BOOL receivePixels(int fd, CVPixelBufferRef pixels) {
    const uint8_t request = ASTON_FRAME_REQUEST;
    if (write(fd, &request, 1) != 1 || CVPixelBufferLockBaseAddress(pixels, 0)) return NO;
    size_t width = CVPixelBufferGetWidth(pixels) * 4;
    size_t stride = CVPixelBufferGetBytesPerRow(pixels);
    uint8_t *base = CVPixelBufferGetBaseAddress(pixels);
    BOOL ok = base && stride >= width;
    for (size_t y = 0; ok && y < CVPixelBufferGetHeight(pixels); ++y) {
        size_t offset = 0;
        while (offset < width) {
            ssize_t n = read(fd, base + y * stride + offset, width - offset);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) { ok = NO; break; }
            offset += (size_t)n;
        }
    }
    CVPixelBufferUnlockBaseAddress(pixels, 0);
    return ok;
}

@interface StreamSource : NSObject {
    CMVideoFormatDescriptionRef _desc;
    int _fd;
    unsigned _mode, _frames, _clients;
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
    _worker = dispatch_queue_create("org.unixnu.camera.frames", DISPATCH_QUEUE_SERIAL);
    AstonCamStartReq raw;
    if (!aston_cam_layout(mode, &raw) || mode == 0 ||
        CMVideoFormatDescriptionCreate(NULL, kCVPixelFormatType_32BGRA, raw.width/4, raw.height/4,
                                       NULL, &_desc)) return nil;
    id format = [[NSClassFromString(@"CMIOExtensionStreamFormat") alloc]
        initWithFormatDescription:_desc maxFrameDuration:duration() minFrameDuration:duration()
        validFrameDurations:nil];
    if (!format) return nil;
    _formats = @[format];
    return self;
}
- (void)dealloc { if (_desc) CFRelease(_desc); }
- (NSSet *)availableProperties { return keys(@[@"StreamActiveFormatIndex", @"StreamFrameDuration", @"StreamPosition",
                                            @"StreamDeviceHasWideCamera", @"StreamDeviceHasUltraWideCamera"]); }
- (id)streamPropertiesForProperties:(NSSet *)props error:(NSError **)error {
    (void)props; (void)error;
    NSObject *result = [[NSClassFromString(@"CMIOExtensionStreamProperties") alloc] initWithDictionary:@{}];
    [result setActiveFormatIndex:@0];
    property(result, "CMIOExtensionPropertyStreamPosition",
             @(_mode == ASTON_CAM_MODE_S5K3P9 ? AVCaptureDevicePositionFront : AVCaptureDevicePositionBack));
    property(result, "CMIOExtensionPropertyStreamDeviceHasWideCamera", @(_mode != ASTON_CAM_MODE_IMX355));
    property(result, "CMIOExtensionPropertyStreamDeviceHasUltraWideCamera", @(_mode == ASTON_CAM_MODE_IMX355));
    [result setFrameDuration:CFBridgingRelease(CMTimeCopyAsDictionary(duration(), NULL))];
    return result;
}
- (BOOL)setStreamProperties:(NSObject *)props error:(NSError **)error {
    if (props.activeFormatIndex.unsignedIntegerValue == 0) return YES;
    if (error) *error = [NSError errorWithDomain:NSPOSIXErrorDomain code:EINVAL userInfo:nil];
    return NO;
}
- (BOOL)authorizedToStartStreamForClient:(NSObject *)client {
    NSString *signer = [client respondsToSelector:@selector(signingID)] ? client.signingID : nil;
    BOOL allowed = [signer isEqual:@"com.apple.camera"] || [signer isEqual:@"com.apple.cameracaptured"] ||
                   [signer isEqual:@"com.apple.mediaserverd"];
    if (!allowed) stage(@"client-denied", _mode, 0);
    return allowed;
}
- (BOOL)deliver {
    CMVideoDimensions dims = CMVideoFormatDescriptionGetDimensions(_desc);
    CVPixelBufferRef pixels = NULL;
    NSDictionary *attrs = @{(__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey:@{}};
    if (CVPixelBufferCreate(NULL, dims.width, dims.height, kCVPixelFormatType_32BGRA,
                            (__bridge CFDictionaryRef)attrs, &pixels)) return NO;
    CMSampleBufferRef sample = NULL;
    if (receivePixels(_fd, pixels)) {
        CMTime now = CMClockGetTime(CMClockGetHostTimeClock());
        CMSampleTimingInfo timing = {duration(), now, kCMTimeInvalid};
        if (!CMSampleBufferCreateReadyWithImageBuffer(NULL, pixels, _desc, &timing, &sample)) {
            CMTime ns = CMTimeConvertScale(now, NSEC_PER_SEC, kCMTimeRoundingMethod_Default);
            [_stream sendSampleBuffer:sample discontinuity:0 hostTimeInNanoseconds:ns.value];
            CFRelease(sample);
            ++_frames;
            if (_frames == 1 || _frames % 50 == 0) stage(@"streaming", _mode, _frames);
        }
    }
    CVPixelBufferRelease(pixels);
    return sample != NULL;
}
- (void)closeOnWorker {
    if (_timer) { dispatch_source_cancel(_timer); _timer = nil; }
    if (_fd >= 0) { close(_fd); _fd = -1; }
    _clients = 0;
}
- (BOOL)startStreamAndReturnError:(NSError **)error {
    __block BOOL ok = NO;
    dispatch_sync(_worker, ^{
        if (self->_clients) { self->_clients++; ok = YES; return; }
        struct sockaddr_un addr = aston_pipe_addr();
        int fd = socket(AF_UNIX, SOCK_STREAM, 0);
        if (fd < 0) return;
        aston_pipe_timeout(fd);
        uint8_t mode = self->_mode, ack = 0;
        if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) || write(fd, &mode, 1) != 1 ||
            read(fd, &ack, 1) != 1 || ack != mode) {
            close(fd);
            stage(@"start-failed", mode, 0);
            return;
        }
        self->_fd = fd;
        self->_frames = 0;
        self->_clients = 1;
        self->_timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, self->_worker);
        dispatch_source_set_timer(self->_timer, DISPATCH_TIME_NOW, NSEC_PER_SEC/10, NSEC_PER_MSEC);
        dispatch_source_set_event_handler(self->_timer, ^{
            @autoreleasepool {
                if (![self deliver]) {
                    stage(@"frame-failed", mode, self->_frames);
                    [self closeOnWorker];
                }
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
        if (self->_clients && --self->_clients == 0) {
            [self closeOnWorker];
            stage(@"stopped", self->_mode, self->_frames);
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
