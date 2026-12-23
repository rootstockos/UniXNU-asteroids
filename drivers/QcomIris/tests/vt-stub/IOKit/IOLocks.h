/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef VT_STUB_IOLOCKS_H
#define VT_STUB_IOLOCKS_H
#include <stdint.h>
#include <pthread.h>
#include <errno.h>
#include <time.h>

#define THREAD_UNINT 0
#define THREAD_AWAKENED 0
#define THREAD_TIMED_OUT 1

struct IOLock {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    bool initialized;
};

static inline void vt_stub_lock_init(IOLock *l) {
    if (!l->initialized) {
        pthread_mutex_init(&l->mu, nullptr);
        pthread_cond_init(&l->cv, nullptr);
        l->initialized = true;
    }
}
static inline IOLock *IOLockAlloc(void) {
    IOLock *l = static_cast<IOLock *>(calloc(1, sizeof(IOLock)));
    if (l) vt_stub_lock_init(l);
    return l;
}
static inline void IOLockFree(IOLock *l) {
    if (!l) return;
    if (l->initialized) {
        pthread_cond_destroy(&l->cv);
        pthread_mutex_destroy(&l->mu);
    }
    free(l);
}
static inline void IOLockLock(IOLock *l) { vt_stub_lock_init(l); pthread_mutex_lock(&l->mu); }
static inline void IOLockUnlock(IOLock *l) { pthread_mutex_unlock(&l->mu); }
static inline void IOLockWakeup(IOLock *l, void *, bool) {
    vt_stub_lock_init(l);
    pthread_cond_broadcast(&l->cv);
}
static inline int IOLockSleep(IOLock *l, void *, int) {
    pthread_cond_wait(&l->cv, &l->mu);
    return THREAD_AWAKENED;
}
static inline int IOLockSleepDeadline(IOLock *l, void *, uint64_t deadline, int) {
    struct timespec mono, real;
    clock_gettime(CLOCK_MONOTONIC, &mono);
    clock_gettime(CLOCK_REALTIME, &real);
    const uint64_t now = uint64_t(mono.tv_sec) * 1000000000ULL + uint64_t(mono.tv_nsec);
    if (deadline <= now) return THREAD_TIMED_OUT;
    const uint64_t rem = deadline - now;
    uint64_t targetNs = uint64_t(real.tv_sec) * 1000000000ULL + uint64_t(real.tv_nsec) + rem;
    struct timespec ts;
    ts.tv_sec = time_t(targetNs / 1000000000ULL);
    ts.tv_nsec = long(targetNs % 1000000000ULL);
    const int r = pthread_cond_timedwait(&l->cv, &l->mu, &ts);
    return r == ETIMEDOUT ? THREAD_TIMED_OUT : THREAD_AWAKENED;
}
#endif
