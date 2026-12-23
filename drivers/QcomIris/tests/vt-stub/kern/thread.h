/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef VT_STUB_THREAD_H
#define VT_STUB_THREAD_H
#include <pthread.h>
#include <stdlib.h>

typedef int wait_result_t;
typedef pthread_t thread_t;
#define KERN_SUCCESS 0

struct vt_stub_thread_arg {
    void (*fn)(void *, wait_result_t);
    void *arg;
};
static inline void *vt_stub_thread_entry(void *p) {
    vt_stub_thread_arg a = *static_cast<vt_stub_thread_arg *>(p);
    free(p);
    a.fn(a.arg, 0);
    return nullptr;
}
static inline int kernel_thread_start(void (*fn)(void *, wait_result_t), void *arg, thread_t *out) {
    vt_stub_thread_arg *a = static_cast<vt_stub_thread_arg *>(malloc(sizeof *a));
    if (!a) return -1;
    a->fn = fn;
    a->arg = arg;
    pthread_t th;
    if (pthread_create(&th, nullptr, vt_stub_thread_entry, a) != 0) { free(a); return -1; }
    pthread_detach(th);
    if (out) *out = th;
    return KERN_SUCCESS;
}
static inline void thread_deallocate(thread_t) {}
static inline thread_t current_thread(void) { return pthread_self(); }
static inline void thread_terminate(thread_t) { pthread_exit(nullptr); }
#endif
