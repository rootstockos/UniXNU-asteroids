/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef VT_STUB_IOBUFFERMEMORYDESCRIPTOR_H
#define VT_STUB_IOBUFFERMEMORYDESCRIPTOR_H
#include <IOKit/IOMemoryDescriptor.h>

class IOBufferMemoryDescriptor : public IOMemoryDescriptor {
public:
    void *getBytesNoCopy() const { return backing; }
    static IOBufferMemoryDescriptor *inTaskWithOptions(task_t, IOOptionBits, uint64_t capacity, uint64_t alignment) {
        IOBufferMemoryDescriptor *d = new IOBufferMemoryDescriptor();
        size_t align = alignment < 16 ? 16 : size_t(alignment);
        size_t allocSize = size_t((capacity + align - 1) / align * align);
        void *p = nullptr;
        if (posix_memalign(&p, align, allocSize ? allocSize : align) != 0) { delete d; return nullptr; }
        memset(p, 0, allocSize ? allocSize : align);
        d->backing = static_cast<uint8_t *>(p);
        d->length = capacity;
        d->ownsBacking = true;
        return d;
    }
    static IOBufferMemoryDescriptor *inTaskWithPhysicalMask(task_t t, IOOptionBits opts, uint64_t capacity, uint64_t) {
        return inTaskWithOptions(t, opts, capacity, 4096);
    }
};
#endif
