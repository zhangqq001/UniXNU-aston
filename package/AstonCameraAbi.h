// SPDX-License-Identifier: BSD-2-Clause-Patent
// Shared kernel/userspace ABI for the Aston SM8550 native camera driver.
#ifndef ASTON_CAMERA_ABI_H
#define ASTON_CAMERA_ABI_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ASTON_CAMERA_SERVICE_NAME "AstonCamera"

enum AstonCamMode {
    ASTON_CAM_MODE_TPG = 0,
    ASTON_CAM_MODE_IMX890 = 1,
    ASTON_CAM_MODE_S5K3P9 = 2,
    ASTON_CAM_MODE_IMX355 = 3,
    ASTON_CAM_MODE_COUNT = 4,
};

enum AstonCamSelector {
    ASTON_CAM_SEL_GET_STATUS = 0,
    ASTON_CAM_SEL_POWER_ON = 1,
    ASTON_CAM_SEL_CCI_WRITE_BATCH = 2,
    ASTON_CAM_SEL_CCI_READ16 = 3,
    ASTON_CAM_SEL_START_STREAM = 4,
    ASTON_CAM_SEL_GRAB_FRAME = 5,
    ASTON_CAM_SEL_STOP_STREAM = 6,
    ASTON_CAM_SEL_REBOOT_REASON = 7,
    ASTON_CAM_SEL_FOCUS = 8,
};

// Separate result so existing clients keep the 80-byte status ABI.
// Zero requests initialization. Other inputs are calibrated lens codes.
typedef struct {
    int32_t error;
    uint16_t farCode, nearCode, reference, position;
    uint32_t moves;
} AstonCamFocus;

enum { ASTON_FOCUS_MAX_STEP = 96 };

#define ASTON_REBOOT_MAGIC 0x46424F4F54ULL

enum AstonRebootAction {
    ASTON_REBOOT_ACT_PROBE = 0,
    ASTON_REBOOT_ACT_ARM_BOOTLOADER = 1,
    ASTON_REBOOT_ACT_CLEAR = 2,
};

#define ASTON_CAM_MAX_BATCH 256u
#define ASTON_CAM_MAX_FRAME_BYTES (20u * 1024u * 1024u)

typedef struct {
    uint16_t reg;
    uint16_t val;
    uint8_t value_bytes;
    uint8_t reserved;
    uint16_t delay_us;
} AstonCamRegWrite;

typedef struct {
    uint32_t mode;
    uint32_t width;
    uint32_t height;
    uint32_t dt;
    uint32_t bpp;
    uint32_t stride;
    uint32_t frame_bytes;
    uint32_t settle_cnt;
} AstonCamStartReq;

// RAW10 capture geometry shared by the IOKit user client and the USB UI.
static inline int aston_cam_layout(uint32_t mode, AstonCamStartReq *out) {
    if (!out || mode >= ASTON_CAM_MODE_COUNT) return 0;
    out->mode = mode;
    out->dt = 0x2b;
    out->bpp = 10;
    switch (mode) {
    case ASTON_CAM_MODE_TPG:
        out->width = 640; out->height = 480; out->settle_cnt = 0; break;
    case ASTON_CAM_MODE_IMX890:
        out->width = 4096; out->height = 3072; out->settle_cnt = 46; break;
    case ASTON_CAM_MODE_S5K3P9:
        out->width = 2304; out->height = 1728; out->settle_cnt = 28; break;
    case ASTON_CAM_MODE_IMX355:
        out->width = 3264; out->height = 2448; out->settle_cnt = 32; break;
    default: return 0;
    }
    out->stride = out->width / 4u * 5u;
    out->frame_bytes = out->stride * out->height;
    return out->frame_bytes <= ASTON_CAM_MAX_FRAME_BYTES;
}

typedef struct {
    uint32_t seq;
    uint32_t buf_idx;
    uint32_t bytes;
    uint32_t status;
    uint64_t timestamp_ns;
    uint32_t nonzero_bytes;
    uint32_t fnv1a;
} AstonCamFrameInfo;

typedef struct {
    int32_t stage;
    uint32_t chip_id;
    uint32_t native_cci_id;
    uint32_t cci_ver;
    uint32_t pll0_ok;
    uint32_t smmu_ok;
    uint32_t tpg_frames;
    uint32_t tpg_nonzero;
    uint32_t tpg_hash;
    uint32_t csiphy2_ver;
    uint32_t stream_active;
    uint32_t stream_mode;
    uint32_t frames_captured;
    uint32_t last_err;
    uint32_t csid_irq_last;
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint32_t frame_bytes;
    uint32_t frame_hash;  // FNV-1a sample of the most recent DMA buffer
} AstonCamStatus;

#ifdef __cplusplus
}
#endif

#endif
