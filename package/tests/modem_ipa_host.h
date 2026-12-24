// SPDX-License-Identifier: MIT
// What ModemIpa.cpp uses of the kernel, on the Mac. The registers and the memory are those of the pretended hardware in modem_ipa_host.cpp:
// a write to a register acts at once, and the memory exists twice, as the processor sees it through its cache and as it is. Only clean()
// moves lines between the two, so a missing one is noticed.
#pragma once
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

uint32_t load32(const volatile uint8_t *at);
uint64_t load64(const volatile uint8_t *at);
void store32(volatile uint8_t *at, uint32_t value);
void store64(volatile uint8_t *at, uint64_t value);
void clean(const volatile void *start, size_t length);
static inline void barrier() {}

void IOLog(const char *format, ...) __attribute__((format(printf, 1, 2)));
void IOSleep(unsigned ms);
void clock_get_uptime(uint64_t *ticks);
static inline void absolutetime_to_nanoseconds(uint64_t ticks, uint64_t *ns) {*ns = ticks;}
bool PE_parse_boot_argn(const char *name, void *value, size_t size);
void *hostAllocate(size_t size);
#define IOMallocType(type) static_cast<type *>(hostAllocate(sizeof(type)))

typedef uint32_t IOOptionBits;
typedef uint64_t IOByteCount;
typedef int IOReturn;
enum {kIOReturnSuccess = 0, kIOMapAnywhere = 1, kIOMapInhibitCache = 2, kIODirectionInOut = 4, kIOMemoryPhysicallyContiguous = 8, kIOMemoryMapperNone = 16};
static void *const kernel_task = nullptr;
struct IOMemoryMap {uint8_t *at; uintptr_t getVirtualAddress() {return reinterpret_cast<uintptr_t>(at);}};
struct IODeviceMemory {
    IOMemoryMap window;
    static IODeviceMemory *withRange(uint64_t base, uint64_t size);
    IOMemoryMap *map(IOOptionBits) {return &window;}
    void release() {}
};
struct IOBufferMemoryDescriptor {
    static IOBufferMemoryDescriptor *inTaskWithPhysicalMask(void *task, IOOptionBits options, size_t size, uint64_t mask);
    IOReturn prepare() {return kIOReturnSuccess;}
    void *getBytesNoCopy();
    uint64_t getPhysicalSegment(uint64_t at, IOByteCount *length, IOOptionBits options);
};
