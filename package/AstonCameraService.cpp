// SPDX-License-Identifier: BSD-2-Clause-Patent
// IOKit service and IOUserClient for AstonCamera, exposing hardware CCI,
// CSIPHY2/CSID-LITE0/VFE-LITE0 streaming, and double-buffered DMA frame rings
// to authorized userspace clients (e.g., unixnu-sideloadd).
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOLib.h>
#include "AstonCameraAbi.h"

extern "C" IOBufferMemoryDescriptor *aston_camera_memory(uint32_t type);
extern "C" int aston_camera_get_status(AstonCamStatus *out);
extern "C" int aston_camera_power_on(uint32_t mode, AstonCamStatus *out);
extern "C" int aston_camera_cci_write_batch(const AstonCamRegWrite *writes, uint32_t count);
extern "C" int aston_camera_cci_read16(uint16_t reg, uint16_t *val_out);
extern "C" int aston_camera_start_stream(const AstonCamStartReq *req, AstonCamStatus *out);
extern "C" int aston_camera_grab_frame(uint32_t timeout_ms, AstonCamFrameInfo *out);
extern "C" int aston_camera_stop_stream(AstonCamStatus *out);
extern "C" int aston_camera_focus(uint16_t target, AstonCamFocus *out);
extern "C" int aston_reboot_reason_ctl(uint32_t action, uint64_t *out_info);

extern "C" { volatile int32_t aston_camera_service_state = 0; }

// Camera matching in 24A446 selects the generic MediaCapture plug-in for
// this superclass. The public registry name and IOUserClient stay unchanged.
class AppleCamera : public IOService {
    OSDeclareDefaultStructors(AppleCamera)
};
OSDefineMetaClassAndStructors(AppleCamera, IOService)

class AstonCamera : public AppleCamera {
    OSDeclareDefaultStructors(AstonCamera)
public:
    bool startCamera() {
        setName(ASTON_CAMERA_SERVICE_NAME);
        setProperty("NativeSandboxGrantProcess", "unixnu-sideloadd,mediaserverd,cameracaptured");
        setProperty("IOUserClientClass", "AstonCameraUserClient");
        registerService();
        return true;
    }
};
OSDefineMetaClassAndStructors(AstonCamera, AppleCamera)

class AstonCameraUserClient : public IOUserClient {
    OSDeclareDefaultStructors(AstonCameraUserClient)
public:
    bool initWithTask(task_t task, void *security, UInt32 type, OSDictionary *properties) override {
        return IOUserClient::initWithTask(task, security, type, properties);
    }

    bool start(IOService *provider) override {
        if (!OSDynamicCast(AstonCamera, provider) || !IOUserClient::start(provider)) return false;
        return true;
    }

    IOReturn clientClose() override {
        AstonCamStatus ignored{};
        (void)aston_camera_stop_stream(&ignored);
        terminate();
        return kIOReturnSuccess;
    }

    IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) override {
        IOBufferMemoryDescriptor *m = aston_camera_memory(type);
        if (!m) return kIOReturnBadArgument;
        *options = 0;
        *memory = m;  // caller consumes retained reference
        return kIOReturnSuccess;
    }

    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                            IOExternalMethodDispatch *, OSObject *, void *) override {
        if (!args) return kIOReturnBadArgument;
        switch (selector) {
        case ASTON_CAM_SEL_GET_STATUS: {
            if (args->scalarInputCount || !args->structureOutput || args->structureOutputSize != sizeof(AstonCamStatus))
                return kIOReturnBadArgument;
            const int rc = aston_camera_get_status(static_cast<AstonCamStatus *>(args->structureOutput));
            return rc == 0 ? kIOReturnSuccess : kIOReturnNotReady;
        }
        case ASTON_CAM_SEL_POWER_ON: {
            if (args->scalarInputCount != 1 || !args->structureOutput || args->structureOutputSize != sizeof(AstonCamStatus))
                return kIOReturnBadArgument;
            const uint32_t mode = static_cast<uint32_t>(args->scalarInput[0]);
            const int rc = aston_camera_power_on(mode, static_cast<AstonCamStatus *>(args->structureOutput));
            return rc == 0 ? kIOReturnSuccess : kIOReturnError;
        }
        case ASTON_CAM_SEL_CCI_WRITE_BATCH: {
            if (args->scalarInputCount || !args->structureInput
                || args->structureInputSize < sizeof(AstonCamRegWrite)
                || (args->structureInputSize % sizeof(AstonCamRegWrite)) != 0)
                return kIOReturnBadArgument;
            const uint32_t count = static_cast<uint32_t>(args->structureInputSize / sizeof(AstonCamRegWrite));
            if (count == 0 || count > ASTON_CAM_MAX_BATCH) return kIOReturnBadArgument;
            const int rc = aston_camera_cci_write_batch(
                static_cast<const AstonCamRegWrite *>(args->structureInput), count);
            return rc == 0 ? kIOReturnSuccess : kIOReturnError;
        }
        case ASTON_CAM_SEL_CCI_READ16: {
            if (args->scalarInputCount != 1 || args->scalarOutputCount != 1 || !args->scalarOutput)
                return kIOReturnBadArgument;
            uint16_t val = 0;
            const int rc = aston_camera_cci_read16(static_cast<uint16_t>(args->scalarInput[0] & 0xffffu), &val);
            if (rc != 0) return kIOReturnError;
            args->scalarOutput[0] = val;
            return kIOReturnSuccess;
        }
        case ASTON_CAM_SEL_START_STREAM: {
            if (args->scalarInputCount || !args->structureInput || args->structureInputSize != sizeof(AstonCamStartReq)
                || !args->structureOutput || args->structureOutputSize != sizeof(AstonCamStatus))
                return kIOReturnBadArgument;
            const int rc = aston_camera_start_stream(
                static_cast<const AstonCamStartReq *>(args->structureInput),
                static_cast<AstonCamStatus *>(args->structureOutput));
            return rc == 0 ? kIOReturnSuccess : kIOReturnError;
        }
        case ASTON_CAM_SEL_GRAB_FRAME: {
            if (args->scalarInputCount != 1 || !args->structureOutput || args->structureOutputSize != sizeof(AstonCamFrameInfo))
                return kIOReturnBadArgument;
            const uint32_t timeoutMs = static_cast<uint32_t>(args->scalarInput[0]);
            const int rc = aston_camera_grab_frame(timeoutMs, static_cast<AstonCamFrameInfo *>(args->structureOutput));
            return rc == 0 ? kIOReturnSuccess : (rc == -60 ? kIOReturnTimeout : kIOReturnNotReady);
        }
        case ASTON_CAM_SEL_STOP_STREAM: {
            if (args->scalarInputCount || !args->structureOutput || args->structureOutputSize != sizeof(AstonCamStatus))
                return kIOReturnBadArgument;
            const int rc = aston_camera_stop_stream(static_cast<AstonCamStatus *>(args->structureOutput));
            return rc == 0 ? kIOReturnSuccess : kIOReturnError;
        }
        case ASTON_CAM_SEL_FOCUS: {
            if (args->scalarInputCount != 1 || !args->scalarInput || args->scalarInput[0] > 1023u ||
                args->structureInputSize || !args->structureOutput ||
                args->structureOutputSize != sizeof(AstonCamFocus))
                return kIOReturnBadArgument;
            const int rc = aston_camera_focus(static_cast<uint16_t>(args->scalarInput[0]),
                static_cast<AstonCamFocus *>(args->structureOutput));
            return rc == 0 ? kIOReturnSuccess : kIOReturnNotReady;
        }
        case ASTON_CAM_SEL_REBOOT_REASON: {
            if (args->scalarInputCount != 2 || args->scalarOutputCount != 2 || !args->scalarOutput)
                return kIOReturnBadArgument;
            if (args->scalarInput[0] != ASTON_REBOOT_MAGIC || args->scalarInput[1] > static_cast<uint64_t>(ASTON_REBOOT_ACT_CLEAR))
                return kIOReturnBadArgument;
            uint64_t info = 0;
            const int rc = aston_reboot_reason_ctl(static_cast<uint32_t>(args->scalarInput[1]), &info);
            args->scalarOutput[0] = static_cast<uint64_t>(static_cast<int64_t>(rc));
            args->scalarOutput[1] = info;
            return kIOReturnSuccess;
        }
        default:
            return kIOReturnUnsupported;
        }
    }
};
OSDefineMetaClassAndStructors(AstonCameraUserClient, IOUserClient)

extern "C" void aston_camera_service_start(void) {
    AstonCamera *cam = OSTypeAlloc(AstonCamera);
    if (!cam || !cam->init() || !cam->attach(IOService::getPlatform())) {
        if (cam) cam->release();
        aston_camera_service_state = -1;
        return;
    }
    if (!cam->start(IOService::getPlatform()) || !cam->startCamera()) {
        cam->detach(IOService::getPlatform());
        cam->release();
        aston_camera_service_state = -2;
        return;
    }
    aston_camera_service_state = 1;
    cam->release();
}
