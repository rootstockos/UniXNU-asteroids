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

// Who asks: iOS's camera server, by the place of its program on the system volume. Its name alone is no proof: any program may be called that, and
// any process may give itself a name (sysctl kern.procname). NativeSandboxGrantProcess below goes by the name and lets such a process past its
// sandbox, and pictures from here need neither iOS's permission nor its sign that the camera is in use.
extern "C" {
struct proc *current_proc(void);
struct vnode *proc_getexecutablevnode(struct proc *);
int vn_getpath(struct vnode *, char *, int *);
int vnode_put(struct vnode *);
}
static bool cameraServer() {
    char path[128] = "";
    int length = sizeof path;
    struct vnode *program = proc_getexecutablevnode(current_proc());
    const bool is = program && !vn_getpath(program, path, &length) && !strcmp(path, "/usr/libexec/cameracaptured");
    if (program) vnode_put(program);
    if (!is) IOLog("[camera] service refused to %s\n", path[0] ? path : "a program without a path");
    return is;
}

class AppleCamera : public IOService {
    OSDeclareDefaultStructors(AppleCamera)
};
OSDefineMetaClassAndStructors(AppleCamera, IOService)

class AsteroidsCameraClient : public IOUserClient {
    OSDeclareDefaultStructors(AsteroidsCameraClient)
public:
    using IOUserClient::initWithTask;
    bool initWithTask(task_t task, void *security, UInt32 type) override {
        return task == current_task() && cameraServer() && IOUserClient::initWithTask(task, security, type);
    }
    bool start(IOService *provider) override {return OSDynamicCast(AppleCamera, provider) && IOUserClient::start(provider);}
    IOReturn clientClose() override {       // also when the process ends
        asteroids_camera_light(this, 0, 0);
        asteroids_camera_stop(this);
        terminate();
        return kIOReturnSuccess;
    }
    void stop(IOService *provider) override {
        asteroids_camera_light(this, 0, 0);
        asteroids_camera_stop(this);
        IOUserClient::stop(provider);
    }
    IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) override {
        IOMemoryDescriptor *m = static_cast<IOMemoryDescriptor *>(static_cast<IOBufferMemoryDescriptor *>(type ? asteroids_icp_memory() : asteroids_camera_memory()));
        if (type > 1 || !m) return kIOReturnBadArgument;
        m->retain();                        // the caller consumes it
        *options = type ? 0 : kIOMapReadOnly;
        *memory = m;
        return kIOReturnSuccess;
    }
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *, OSObject *, void *) override {
        static const struct {uint8_t in, out;} shape[] = {{3, 5}, {0, 0}, {2, 5}, {1, 0}, {0, 0}, {1, 0}, {0, 4}, {2, 0}};
        if (isInactive()) return kIOReturnNotOpen;       // closed by another thread of the same process
        if (selector > AppleCameraLight || args->scalarInputCount != shape[selector].in || args->scalarOutputCount < shape[selector].out) return kIOReturnBadArgument;
        int rc = 0;
        switch (selector) {
        case AppleCameraStart:
            rc = asteroids_camera_start(this, args->scalarInput[0], args->scalarInput[1], args->scalarInput[2], args->scalarOutput);
            break;
        case AppleCameraStop: asteroids_camera_stop(this); break;
        case AppleCameraNext: rc = asteroids_camera_next(this, args->scalarInput[0], (unsigned)(args->scalarInput[1] & 0xffff), args->scalarOutput); break;
        case AppleCameraExpose: rc = asteroids_camera_expose(this, args->scalarInput[0]); break;
        case AppleCameraFocus: rc = asteroids_camera_focus(this, args->scalarInput[0]); break;
        case AppleCameraLight: rc = asteroids_camera_light(this, args->scalarInput[0], args->scalarInput[1]); break;
        case AppleCameraDraw:
            if (!args->structureInput || args->structureInputSize != sizeof(asteroids_camera_drawing)) return kIOReturnBadArgument;
            rc = asteroids_camera_draw(this, static_cast<const asteroids_camera_drawing *>(args->structureInput), args->scalarOutput);
            break;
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
