// SPDX-License-Identifier: BSD-2-Clause-Patent
// The service iOS's camera server finds its capture plug-in by: with an IOKit class of the name "AppleCamera", CMCapture loads
// /System/Library/MediaCapture/ISP.mediacapture (hal/CameraPlugIn.m), which opens this service for the frames. All the work is in
// CameraProbe.cpp; here are only the classes, registered late as ShengAudioService's (static initializer taken out of __mod_init_func by the build).
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <sys/errno.h>
#include "CameraHw.h"
#define KERNEL_CAMERA 1
#include "CameraService.h"

class AppleCamera : public IOService {
    OSDeclareDefaultStructors(AppleCamera)
};
OSDefineMetaClassAndStructors(AppleCamera, IOService)

class AsteroidsCameraClient : public IOUserClient {
    OSDeclareDefaultStructors(AsteroidsCameraClient)
public:
    bool start(IOService *provider) override {return OSDynamicCast(AppleCamera, provider) && IOUserClient::start(provider);}
    IOReturn clientClose() override {       // also when the process ends
        asteroids_camera_stop(this);
        terminate();
        return kIOReturnSuccess;
    }
    void stop(IOService *provider) override {
        asteroids_camera_stop(this);
        IOUserClient::stop(provider);
    }
    IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) override {
        IOMemoryDescriptor *m = static_cast<IOMemoryDescriptor *>(static_cast<IOBufferMemoryDescriptor *>(asteroids_camera_memory()));
        if (type || !m) return kIOReturnBadArgument;
        m->retain();                        // the caller consumes it
        *options = kIOMapReadOnly;
        *memory = m;
        return kIOReturnSuccess;
    }
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *, OSObject *, void *) override {
        static const struct {uint8_t in, out;} shape[] = {{0, 4}, {0, 0}, {2, 4}, {1, 0}, {0, 0}};
        if (selector > AppleCameraLog || args->scalarInputCount != shape[selector].in || args->scalarOutputCount < shape[selector].out) return kIOReturnBadArgument;
        int rc = 0;
        switch (selector) {
        case AppleCameraStart:
            args->scalarOutput[0] = CAMERA_WIDTH;
            args->scalarOutput[1] = CAMERA_HEIGHT;
            args->scalarOutput[2] = CAMERA_LINE;
            args->scalarOutput[3] = (CAMERA_FRAME + 0x3fff) & ~0x3fffu;
            rc = asteroids_camera_start(this);
            break;
        case AppleCameraStop: asteroids_camera_stop(this); break;
        case AppleCameraNext: rc = asteroids_camera_next(this, args->scalarInput[0], (unsigned)(args->scalarInput[1] & 0xffff), args->scalarOutput); break;
        case AppleCameraExpose: rc = asteroids_camera_expose(this, args->scalarInput[0]); break;
        default:
            if (!args->structureInput) return kIOReturnBadArgument;
            asteroids_camera_log(static_cast<const char *>(args->structureInput), args->structureInputSize);
        }
        args->scalarOutputCount = shape[selector].out;
        return !rc ? kIOReturnSuccess : rc == 1 ? kIOReturnTimeout : rc == -ENXIO ? kIOReturnNotOpen : kIOReturnError;
    }
};
OSDefineMetaClassAndStructors(AsteroidsCameraClient, IOUserClient)

void asteroids_camera_publish(void) {
    IOService *platform = IOService::getPlatform();
    AppleCamera *camera = OSTypeAlloc(AppleCamera);
    if (camera && camera->init() && camera->attach(platform)) {
        // The kernel lets the camera server open this service in spite of its sandbox (patches/xnu-12377 zzw).
        camera->setProperty("NativeSandboxGrantProcess", "cameracaptured");
        camera->setProperty("IOUserClientClass", "AsteroidsCameraClient");
        if (camera->start(platform)) camera->registerService();
        else camera->detach(platform);
    }
    OSSafeReleaseNULL(camera);              // the platform's attachment keeps it
}
