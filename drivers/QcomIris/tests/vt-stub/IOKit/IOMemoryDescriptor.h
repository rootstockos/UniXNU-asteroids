/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef VT_STUB_IOMEMORYDESCRIPTOR_H
#define VT_STUB_IOMEMORYDESCRIPTOR_H
#include <IOKit/IOLib.h>
#include <stdint.h>

class IOMemoryMap {
public:
    void *addr = nullptr;
    uint32_t refs = 1;
    uintptr_t getVirtualAddress() const { return reinterpret_cast<uintptr_t>(addr); }
    void release() { if (--refs == 0) delete this; }
};

class IOMemoryDescriptor {
public:
    uint8_t *backing = nullptr;
    uint64_t length = 0;
    bool ownsBacking = false;
    uint32_t refs = 1;
    unsigned flushes = 0;
    uint64_t flushed = 0;
    virtual ~IOMemoryDescriptor() { if (ownsBacking && backing) free(backing); }
    uint64_t getLength() const { return length; }
    IOReturn prepare() { return kIOReturnSuccess; }
    IOReturn complete() { return kIOReturnSuccess; }
    void retain() { ++refs; }
    void release() { if (--refs == 0) delete this; }
    int performOperation(int, uint64_t, uint64_t bytes) { ++flushes; flushed += bytes; return 0; }
    IOMemoryMap *createMappingInTask(task_t, uint64_t, IOOptionBits) {
        IOMemoryMap *m = new IOMemoryMap();
        m->addr = backing;
        return m;
    }
    static IOMemoryDescriptor *withAddressRange(uint64_t address, uint64_t len, IOOptionBits, task_t) {
        IOMemoryDescriptor *d = new IOMemoryDescriptor();
        d->backing = reinterpret_cast<uint8_t *>(uintptr_t(address));
        d->length = len;
        d->ownsBacking = false;
        return d;
    }
};
#endif
