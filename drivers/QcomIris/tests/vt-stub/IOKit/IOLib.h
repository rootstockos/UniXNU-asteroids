/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef VT_STUB_IOLIB_H
#define VT_STUB_IOLIB_H
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdarg.h>
#include <time.h>
#include <unistd.h>
#include <IOKit/IOLocks.h>

typedef int IOReturn;
typedef int kern_return_t;
typedef uint32_t IOOptionBits;
typedef uint64_t AbsoluteTime;
typedef void *task_t;
typedef void *ipc_space_t;
typedef uint32_t mach_port_name_t;

enum : IOReturn {
    kIOReturnSuccess = 0,
    kIOReturnNoMemory = -536870211,
    kIOReturnBadArgument = -536870206,
    kIOReturnNotPermitted = -536870174,
};
enum : IOOptionBits {
    kIODirectionOut = 1,
    kIODirectionInOut = 3,
    kIOMemoryPageable = 0x100,
    kIOMemoryPhysicallyContiguous = 0x200,
    kIOMapAnywhere = 0x1,
};
enum { kIOMemoryIncoherentIOFlush = 1, kMillisecondScale = 1000000 };

extern task_t kernel_task;
task_t current_task(void);

static inline void *IOMalloc(size_t n) { return malloc(n ? n : 1); }
static inline void *IOMallocZero(size_t n) { return calloc(1, n ? n : 1); }
static inline void IOFree(void *p, size_t) { free(p); }
static inline void IOSleep(unsigned ms) { usleep(ms * 1000u); }
static inline void IOLog(const char *, ...) {}

static inline uint64_t mach_absolute_time(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return uint64_t(ts.tv_sec) * 1000000000ULL + uint64_t(ts.tv_nsec);
}
static inline void nanoseconds_to_absolutetime(uint64_t ns, uint64_t *out) { *out = ns; }
static inline void clock_interval_to_deadline(uint32_t interval, uint32_t scale, uint64_t *deadline) {
    *deadline = mach_absolute_time() + uint64_t(interval) * uint64_t(scale);
}
template <typename T>
static inline bool OSCompareAndSwapPtr(void *oldVal, void *newVal, T **addr) {
    T *expected = static_cast<T *>(oldVal);
    return __atomic_compare_exchange_n(addr, &expected, static_cast<T *>(newVal), false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}
#define OSSafeReleaseNULL(p) do { if (p) { (p)->release(); (p) = nullptr; } } while (0)
#endif
