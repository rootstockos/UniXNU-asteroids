// SPDX-License-Identifier: BSD-2-Clause-Patent
// `stacks` on a process of its own (with an argument: with the thread times UniXNU's kernel has): one thread computes, one takes page faults, one sleeps. Prints the recording; its last lines name the threads.
#define main live_main
#include "../LiveTool.m"
#undef main
#include <pthread.h>
#include <sys/mman.h>
static uint64_t ids[3];
static void *spin(void *no) { pthread_threadid_np(NULL, &ids[0]); for (volatile uint64_t x = 0;; ++x) {} return no; }
static void *touch(void *no) {
    pthread_threadid_np(NULL, &ids[1]);
    for (;;) {
        char *p = mmap(NULL, 4 << 20, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
        for (int i = 0; i < 4 << 20; i += 16384) p[i] = 1;
        munmap(p, 4 << 20);
    }
    return no;
}
static void *nap(void *no) { pthread_threadid_np(NULL, &ids[2]); for (;;) sleep(100); return no; }
int main(int argc, char **argv) {
    (void)argv; plain_times = argc > 1;
    pthread_t t; void *(*what[])(void *) = {spin, touch, nap};
    for (int i = 0; i < 3; ++i) pthread_create(&t, NULL, what[i], NULL);
    usleep(100000);
    char name[256]; proc_name(getpid(), name, sizeof name);
    const int bad = stacks(name, 0.6, 2, false);
    printf("ids %llu %llu %llu\n", ids[0], ids[1], ids[2]);
    return bad;
}
