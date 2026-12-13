// SPDX-License-Identifier: MIT
// PJE110 camera integration hooks for 24A446 cameracaptured (loaded via ISP.mediacapture).
// Eliminates the broken VM "Default" D94 fallback, suppresses failing Portrait/SDOF CI prewarm
// shaders, and maps the three working CMIO sensors to Back Wide, Front, and Back Ultra Wide.
#import <Foundation/Foundation.h>
#import <dlfcn.h>
#import <objc/runtime.h>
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
    if (removed || rc)
        NSLog(@"[AstonCameraDevice] outputs role=%ld enabled=%d omitted=0x%x rc=%d",
              (long)role, enabled ? 1 : 0, removed, rc);
    return rc;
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

static void aston_install_hooks(void) {
    static dispatch_once_t onceToken;
    dispatch_once(&onceToken, ^{
        @autoreleasepool {
            for (unsigned i = 0; i < 3; ++i) {
                gAstonUUIDs[i] = aston_camera_id(kAstonRoles[i].mode, 0).UUIDString;
            }

            BOOL portraitOK = NO;
            BOOL sdofOK = NO;
            BOOL devInitOK = NO;
            BOOL copyStreamsOK = NO;
            BOOL backingInitOK = NO;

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

            NSLog(@"[AstonCameraDevice] hooks portrait=%d sdof=%d devInit=%d copyStreams=%d backingInit=%d",
                  portraitOK ? 1 : 0, sdofOK ? 1 : 0, devInitOK ? 1 : 0,
                  copyStreamsOK ? 1 : 0, backingInitOK ? 1 : 0);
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
