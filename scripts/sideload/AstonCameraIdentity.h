// SPDX-License-Identifier: MIT
#pragma once
#import <Foundation/Foundation.h>
#include "AstonCameraAbi.h"

static inline NSUUID *aston_camera_id(unsigned mode, unsigned stream) {
    return [[NSUUID alloc] initWithUUIDString:
            [NSString stringWithFormat:@"a2a38851-68f7-4ce9-8160-65721959%02u%02u", mode, stream]];
}

static inline NSString *aston_camera_port(unsigned mode) {
    switch (mode) {
        case ASTON_CAM_MODE_IMX890: return @"Back Camera";
        case ASTON_CAM_MODE_S5K3P9: return @"Front Camera";
        case ASTON_CAM_MODE_IMX355: return @"Back Ultra Wide Camera";
        default: return nil;
    }
}
