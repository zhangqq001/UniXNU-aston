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
enum { DeviceUnavailable = -12786 };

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
            NSUUID *primary = aston_camera_id(ASTON_CAM_MODE_IMX890, 0);
            for (id<AstonDeviceDiscovery> device in [session devices]) {
                if (![(id)device respondsToSelector:@selector(deviceID)] ||
                    ![primary isEqual:device.deviceID]) continue;
                CFTypeRef camera = NULL;
                int32_t rc = create(allocator, primary.UUIDString, session, &camera);
                NSLog(@"[AstonCameraDevice] create wide rc=%d ready=%d", rc, camera != NULL);
                if (rc || !camera) return rc ? rc : DeviceUnavailable;
                *out = camera;
                return 0;
            }
            NSLog(@"[AstonCameraDevice] awaiting wide source registration");
        } @catch (NSException *exception) {
            NSLog(@"[AstonCameraDevice] discovery exception %@", exception.name);
        }
    }
    return DeviceUnavailable;
}
