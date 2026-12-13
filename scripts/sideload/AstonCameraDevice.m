// SPDX-License-Identifier: MIT
// PJE110 default capture device for the 24A446 AppleCamera service ABI.
// The original CMIO service is the only image source. Do not wait for a
// provider here: cameracaptured can be registering it on this same queue.
#import <Foundation/Foundation.h>
#import <dlfcn.h>
#import "AstonCameraIdentity.h"

@protocol AstonDeviceDiscovery
+ (id)sharedInstance;
- (NSArray *)devices;
- (NSUUID *)deviceID;
@end

typedef int32_t (*CreateFromExtension)(CFAllocatorRef, NSString *, id, CFTypeRef *);
typedef void *(*GetDerivedStorage)(CFTypeRef);
enum { DeviceUnavailable = -12786 };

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
    return [(__bridge NSString *)ref isEqualToString:expected];
}

static BOOL aston_cf_has_prefix(const void *ptr, NSString *prefix) {
    if (!ptr || !prefix) return NO;
    CFTypeRef ref = (CFTypeRef)ptr;
    if (CFGetTypeID(ref) != CFStringGetTypeID()) return NO;
    return [(__bridge NSString *)ref hasPrefix:prefix];
}

static NSMutableArray *gRetainedPeers = nil;

__attribute__((visibility("default")))
int32_t ISPCaptureDeviceCreate(CFAllocatorRef allocator, CFDictionaryRef options, CFTypeRef *out) {
    (void)options;
    if (!out) return -50;
    *out = NULL;
    @autoreleasepool {
        @try {
            Class<AstonDeviceDiscovery> cls = (Class<AstonDeviceDiscovery>)NSClassFromString(
                @"CMIOExtensionDiscoverySession");
            CreateFromExtension create = (CreateFromExtension)dlsym(RTLD_DEFAULT,
                "CMIOExtensionFigCaptureDeviceCreateInternal");
            if (!create || ![(id)cls respondsToSelector:@selector(sharedInstance)]) {
                NSLog(@"[AstonCameraDevice] capture interface unavailable");
                return DeviceUnavailable;
            }
            id<AstonDeviceDiscovery> session = [cls sharedInstance];
            if (![(id)session respondsToSelector:@selector(devices)]) return DeviceUnavailable;

            const unsigned modes[3] = {
                ASTON_CAM_MODE_IMX890,
                ASTON_CAM_MODE_IMX355,
                ASTON_CAM_MODE_S5K3P9,
            };
            NSUUID *uuids[3] = {
                aston_camera_id(modes[0], 0),
                aston_camera_id(modes[1], 0),
                aston_camera_id(modes[2], 0),
            };
            NSString *portTypes[3] = {
                aston_sym_str("kFigCapturePortType_BackFacingCamera", @"PortTypeBack"),
                aston_sym_str("kFigCapturePortType_BackFacingSuperWideCamera", @"PortTypeBackSuperWide"),
                aston_sym_str("kFigCapturePortType_FrontFacingCamera", @"PortTypeFront"),
            };

            BOOL present[3] = {NO, NO, NO};
            unsigned readyCount = 0;
            for (id<AstonDeviceDiscovery> device in [session devices]) {
                if (![(id)device respondsToSelector:@selector(deviceID)]) continue;
                NSUUID *devID = device.deviceID;
                for (unsigned i = 0; i < 3; ++i) {
                    if (!present[i] && [uuids[i] isEqual:devID]) {
                        present[i] = YES;
                        readyCount++;
                    }
                }
            }
            if (readyCount < 3) {
                NSLog(@"[AstonCameraDevice] awaiting source registration ready=%u/3", readyCount);
                return DeviceUnavailable;
            }

            CFTypeRef devs[3] = {NULL, NULL, NULL};
            int32_t rc = create(allocator, uuids[0].UUIDString, session, &devs[0]);
            if (rc || !devs[0]) {
                NSLog(@"[AstonCameraDevice] create wide rc=%d ready=0", rc);
                return rc ? rc : DeviceUnavailable;
            }

            BOOL secondaryOK = YES;
            for (unsigned i = 1; i < 3; ++i) {
                int32_t subRC = create(allocator, uuids[i].UUIDString, session, &devs[i]);
                if (subRC || !devs[i]) {
                    NSLog(@"[AstonCameraDevice] create mode=%u rc=%d ready=%d", modes[i], subRC, devs[i] != NULL);
                    secondaryOK = NO;
                    break;
                }
            }

            GetDerivedStorage getStorage = (GetDerivedStorage)dlsym(RTLD_DEFAULT, "CMBaseObjectGetDerivedStorage");
            BOOL layoutOK = secondaryOK && (getStorage != NULL);
            void **devS[3] = {NULL, NULL, NULL};
            void **stS[3] = {NULL, NULL, NULL};
            id streams[3] = {nil, nil, nil};

            for (unsigned i = 0; layoutOK && i < 3; ++i) {
                devS[i] = (void **)getStorage(devs[i]);
                if (!devS[i] || !aston_cf_eq_str(devS[i][0], uuids[i].UUIDString) || !devS[i][1]) {
                    layoutOK = NO;
                    break;
                }
                id streamArr = (__bridge id)devS[i][1];
                if (![streamArr isKindOfClass:[NSArray class]] || [(NSArray *)streamArr count] != 1) {
                    layoutOK = NO;
                    break;
                }
                id stObj = [(NSArray *)streamArr objectAtIndex:0];
                CFTypeRef st = (__bridge CFTypeRef)stObj;
                stS[i] = (void **)getStorage(st);
                if (!stS[i] || stS[i][0] != (const void *)st ||
                    !aston_cf_has_prefix(stS[i][3], @"PortType") ||
                    !aston_cf_eq_str(stS[i][6], uuids[i].UUIDString)) {
                    layoutOK = NO;
                    break;
                }
                streams[i] = stObj;
            }

            if (layoutOK) {
                NSMutableArray *allStreams = [NSMutableArray arrayWithCapacity:3];
                for (unsigned i = 0; i < 3; ++i) {
                    CFTypeRef oldPort = (CFTypeRef)stS[i][3];
                    stS[i][3] = (void *)CFRetain((__bridge CFTypeRef)portTypes[i]);
                    CFRelease(oldPort);
                    [allStreams addObject:streams[i]];
                }

                // Detach streams from secondary wrapper devices so invalidating them cannot
                // double-invalidate streams owned by the primary FigCaptureDevice.
                for (unsigned i = 1; i < 3; ++i) {
                    CFTypeRef oldArr = (CFTypeRef)devS[i][1];
                    devS[i][1] = (void *)CFBridgingRetain(@[]);
                    CFRelease(oldArr);
                }

                CFTypeRef oldPrimaryArr = (CFTypeRef)devS[0][1];
                devS[0][1] = (void *)CFBridgingRetain([allStreams copy]);
                CFRelease(oldPrimaryArr);

                @synchronized(cls) {
                    if (!gRetainedPeers) {
                        gRetainedPeers = [NSMutableArray arrayWithCapacity:2];
                    } else {
                        [gRetainedPeers removeAllObjects];
                    }
                    [gRetainedPeers addObject:CFBridgingRelease(devs[1])];
                    [gRetainedPeers addObject:CFBridgingRelease(devs[2])];
                    devs[1] = NULL;
                    devs[2] = NULL;
                }
                NSLog(@"[AstonCameraDevice] create builtin streams=%lu ports=(%@,%@,%@)",
                      (unsigned long)allStreams.count, portTypes[0], portTypes[1], portTypes[2]);
            } else {
                NSLog(@"[AstonCameraDevice] layout check skipped multi-stream assembly; keeping primary wide only");
                for (unsigned i = 1; i < 3; ++i) {
                    if (devs[i]) {
                        CFRelease(devs[i]);
                        devs[i] = NULL;
                    }
                }
            }

            *out = devs[0];
            return 0;
        } @catch (NSException *exception) {
            NSLog(@"[AstonCameraDevice] discovery exception %@", exception.name);
        }
    }
    return DeviceUnavailable;
}
