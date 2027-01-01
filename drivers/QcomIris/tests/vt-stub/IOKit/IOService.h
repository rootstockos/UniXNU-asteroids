/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef VT_STUB_IOSERVICE_H
#define VT_STUB_IOSERVICE_H
#include <IOKit/IOLib.h>

struct OSMetaClass {
    const char *name;
    const char *getClassName() const { return name; }
};

class OSObject {
public:
    uint32_t refs = 1;
    virtual ~OSObject() = default;
    virtual const OSMetaClass *getMetaClass() const { static const OSMetaClass m{"OSObject"}; return &m; }
    void retain() { ++refs; }
    void release() { if (--refs == 0) delete this; }
};

class OSDictionary : public OSObject {};

class OSIterator : public OSObject {
public:
    virtual OSObject *getNextObject() { return nullptr; }
};

class IOUserClient;
class IOService : public OSObject {
public:
    static OSDictionary *serviceMatching(const char *);
    static IOService *waitForMatchingService(OSDictionary *, uint64_t);
    virtual IOReturn newUserClient(task_t, task_t, uint32_t, OSDictionary *, IOUserClient **) { return kIOReturnBadArgument; }
    virtual OSIterator *getClientIterator() { return nullptr; }
    virtual OSObject *getProperty(const char *) const { return nullptr; }
};

#define OSDynamicCast(Type, obj) dynamic_cast<Type *>(obj)
#endif
