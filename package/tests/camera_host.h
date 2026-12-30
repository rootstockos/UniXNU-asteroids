// SPDX-License-Identifier: BSD-2-Clause-Patent
// What CameraProbe.cpp uses of the kernel, on the Mac; the registers and the memory are those of the pretended phone in camera_host.cpp.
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
int pmicGpio(unsigned gpio, bool high);
struct Pmic {                       // the chip with the lights
    int open(uint32_t peripheral);
    int read(uint8_t at, uint8_t *value);
    int write(uint8_t at, uint8_t value);
};

void IOLog(const char *format, ...) __attribute__((format(printf, 1, 2)));
void IOSleep(unsigned ms);
void IODelay(unsigned us);
bool PE_parse_boot_argn(const char *name, void *value, size_t size);
void *hostAllocate(size_t size);
#define IOMallocType(type) static_cast<type *>(hostAllocate(sizeof(type)))

typedef void *thread_t;
typedef int wait_result_t, kern_return_t;
enum {KERN_SUCCESS = 0};
static inline thread_t current_thread() {return nullptr;}
static inline void thread_terminate(thread_t) {}
static inline void thread_deallocate(thread_t) {}
static inline kern_return_t kernel_thread_start(void (*f)(void *, wait_result_t), void *p, thread_t *) {f(p, 0); return 0;}

// One thread is enough here: whoever sleeps on the lock runs the service's thread meanwhile (camera_host.cpp).
struct IOLock {int held;};
enum {THREAD_UNINT = 0, THREAD_AWAKENED = 0, THREAD_TIMED_OUT = 1};
IOLock *IOLockAlloc();
void IOLockLock(IOLock *lock);
void IOLockUnlock(IOLock *lock);
static inline void IOLockWakeup(IOLock *lock, void *, bool) {if (!lock->held) abort();}
int IOLockSleepDeadline(IOLock *lock, void *event, uint64_t deadline, int);
uint64_t mach_absolute_time();
static inline void clock_interval_to_deadline(uint32_t n, uint32_t unit, uint64_t *end) {*end = mach_absolute_time() + (uint64_t)n * unit / 1000;}
#define IOMallocData(size) malloc(size)
#define IOFreeData(p, size) free(p)
#define OSSafeReleaseNULL(p) do {if (p) {(p)->release(); (p) = nullptr;}} while (0)
#define IONewZero(type, count) static_cast<type *>(calloc(count, sizeof(type)))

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
    void release() {}
    void *getBytesNoCopy();
    uint64_t getPhysicalSegment(uint64_t at, IOByteCount *length, IOOptionBits options);
};
