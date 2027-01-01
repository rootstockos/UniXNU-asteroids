/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef VT_STUB_IOUSERCLIENT_H
#define VT_STUB_IOUSERCLIENT_H
#include <IOKit/IOService.h>

enum { kIOExternalMethodArgumentsCurrentVersion = 2 };
struct IOExternalMethodArguments {
    uint32_t version;
    uint32_t selector;
    const uint64_t *scalarInput;
    uint32_t scalarInputCount;
    uint64_t *scalarOutput;
    uint32_t scalarOutputCount;
    void *structureOutput;
    uint32_t structureOutputSize;
};
struct IOExternalMethodArgumentsOpaque;

class IOUserClient : public IOService {
public:
    virtual IOReturn clientClose() { return kIOReturnSuccess; }
    virtual IOReturn callExternalMethod(uint32_t, IOExternalMethodArguments *) { return kIOReturnBadArgument; }
};

class IOUserClient2022 : public IOUserClient {
public:
    virtual IOReturn externalMethod(uint32_t, IOExternalMethodArgumentsOpaque *) { return kIOReturnBadArgument; }
};
#endif
