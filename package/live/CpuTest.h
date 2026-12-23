// SPDX-License-Identifier: BSD-2-Clause-Patent
// `cpu [PROCESS]`: what the basic operations cost on the core we run on, in ns and in cycles of its real clock. The clock is measured with
// additions that depend on each other (one cycle each on every core we know), so no counter of the chip is needed. About five seconds of one
// core and 64 MB of memory; it changes nothing. With PROCESS also whether its main thread may load past older stores (PSTATE.SSBS).
#include <mach/semaphore.h>
#include <pthread.h>
#include <pthread/qos.h>
#include <sys/mman.h>
#include <sys/syscall.h>

static uint64_t now_ns(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
#define KEEP(x) __asm__ volatile("" : "+r"(x))
#define TEN(x) x x x x x x x x x x
// The lowest of ROUNDS times in ns for one of COUNT operations: what interrupts add is left out.
#define TIMED(rounds, count, ...) ({ double best_ = 1e18; for (int r_ = 0; r_ < (rounds); ++r_) { const uint64_t t_ = now_ns(); __VA_ARGS__; \
    best_ = MIN(best_, (double)(now_ns() - t_) / (count)); } best_; })

static double add_ns(int thousands) {      // ns per dependent addition
    uint64_t x = 1; const uint64_t one = 1;
    const uint64_t t = now_ns();
    for (int i = 0; i < thousands * 10; ++i) __asm__ volatile(TEN(TEN("add %0, %0, %1\n")) : "+r"(x) : "r"(one));
    return (double)(now_ns() - t) / (thousands * 1000.0);
}
static double clock_mhz(void) { double best = 1e9; for (int i = 0; i < 20; ++i) best = MIN(best, add_ns(100)); return 1e3 / best; }

// One load after the other through SIZE bytes in random order; one place every STEP bytes.
static double chase(char *area, size_t size, size_t step) {
    const size_t n = size / step;
    uint32_t *order = malloc(n * sizeof *order);
    for (size_t i = 0; i < n; ++i) order[i] = (uint32_t)i;
    uint64_t seed = 88172645463325252ull;
    for (size_t i = n - 1; i > 0; --i) {   // Sattolo: one ring through all places
        seed ^= seed << 13; seed ^= seed >> 7; seed ^= seed << 17;
        const size_t k = seed % i; const uint32_t x = order[i]; order[i] = order[k]; order[k] = x;
    }
    // For steps of a page the place within it changes too, or all would share a few sets of the cache.
    #define PLACE(i) (void **)(area + (size_t)order[i] * step + (step > 64 ? (order[i] * 64ull) % step : 0))
    for (size_t i = 0; i < n; ++i) *PLACE(i) = PLACE((i + 1) % n);
    void **p = PLACE(0);
    free(order);
    const int loads = 200000;
    for (int i = 0; i < loads; ++i) p = *p;
    const double ns = TIMED(3, loads, for (int i = 0; i < loads; ++i) p = *p; KEEP(p));
    return ns;
}
// A load that depends on the last one, behind a store whose address takes about 25 cycles to come out. A core that may load past older stores
// (SSBS = 1) goes on at once; one that may not waits for every such address.
static double load_past_store(void) {
    static uint64_t cell[64] __attribute__((aligned(128)));
    uint64_t q = 0; const uint64_t one = 1;
    const int loops = 100000;
    return TIMED(10, loops, for (int i = 0; i < loops; ++i) {
        uint64_t a = q;
        __asm__ volatile(TEN("mul %0, %0, %2\n") "str xzr, [%3, %0]\n" "ldr %1, [%4, %1]\n" : "+&r"(a), "+&r"(q) : "r"(one), "r"(&cell[32]), "r"(&cell[0]) : "memory");
    });
}
// PSTATE.SSBS of this thread. Only where the kernel reports FEAT_SSBS: elsewhere the instruction does not exist.
static void set_bypass(uint64_t on) { on <<= 12; __asm__ volatile("msr S3_3_C4_C2_6, %0\nisb" : : "r"(on)); }
// What an app does all day: small objects, text, dictionaries. In ns for one of 2000 rounds.
static double everyday(void) {
    return TIMED(10, 2000, @autoreleasepool {
        NSMutableDictionary *d = [NSMutableDictionary dictionary];
        for (int i = 0; i < 2000; ++i) { NSString *key = [NSString stringWithFormat:@"key %d", i & 255]; d[key] = @[key, @(i)]; if (![d[key] count]) abort(); }
    });
}
struct ping { semaphore_t there, back; int count; };
static void *pong(void *p) {
    struct ping *q = p;
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    for (int i = 0; i < q->count; ++i) { semaphore_wait(q->there); semaphore_signal(q->back); }
    return NULL;
}
static int by_size(const void *a, const void *b) { const double x = *(const double *)a, y = *(const double *)b; return (x > y) - (x < y); }

static int main_thread_ssbs(const char *name) {
    static int pids[MAX_PIDS]; int n = proc_listallpids(pids, sizeof pids);
    for (int i = 0; i < n && i < MAX_PIDS; ++i) {
        char have[256] = {0}; task_read_t task; thread_act_array_t list; mach_msg_type_number_t threads = 0;
        if (proc_name(pids[i], have, sizeof have) <= 0 || strcmp(have, name)) continue;
        if (task_read_for_pid(mach_task_self(), pids[i], &task) || task_threads(task, &list, &threads)) break;
        int on = 0, read = 0;
        for (mach_msg_type_number_t k = 0; k < threads; ++k) {
            uint64_t r[34] = {0}; mach_msg_type_number_t words = ARM_THREAD_STATE64_COUNT;
            if (thread_get_state(list[k], ARM_THREAD_STATE64, (thread_state_t)r, &words)) continue;
            const bool set = (uint32_t)r[33] >> 12 & 1;
            ++read; on += set;
            if (!k) printf("%-46s %s (cpsr %08x)\n", "main thread may load past older stores (SSBS)", set ? "yes" : "NO", (uint32_t)r[33]);
        }
        printf("%-46s %d of %d\n", "threads of it that may", on, read);
        return 0;
    }
    fprintf(stderr, "cannot read %s\n", name);
    return 1;
}
static int cpu_test(const char *process) {
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    // How long until the clock is up after half a second of rest, without a touch.
    double ramp[60]; usleep(500000);
    const uint64_t begin = now_ns();
    uint64_t at[60];
    for (int i = 0; i < 60; ++i) { ramp[i] = 1e3 / add_ns(1000); at[i] = now_ns() - begin; }
    const double mhz = clock_mhz();
    #define ROW(name, ns) do { const double ns_ = (ns); printf("%-46s %9.1f ns %8.1f cycles\n", name, ns_, ns_ * mhz / 1e3); } while (0)
    printf("%-46s %9.0f MHz\n", "clock of this core", mhz);
    printf("clock after 0.5 s of rest, ms: MHz            ");
    for (int i = 0; i < 60; i += i < 10 ? 1 : 10) printf(" %.1f:%.0f", at[i] / 1e6, ramp[i]);
    printf("\n");
    char *area = mmap(NULL, 64 << 20, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    if (area == MAP_FAILED) { perror("mmap"); return 1; }
    const uint64_t t0 = now_ns();
    for (size_t i = 0; i < 64 << 20; i += 16384) area[i] = 1;
    ROW("page fault, new memory, one 16 KiB page", (now_ns() - t0) / 4096.0);
    static const struct { const char *name; size_t size, step; } walks[] = {
        {"load, 32 KiB in random order", 32 << 10, 64}, {"load, 256 KiB", 256 << 10, 64}, {"load, 1 MiB", 1 << 20, 64}, {"load, 4 MiB", 4 << 20, 64},
        {"load, 16 MiB", 16 << 20, 64}, {"load, 64 MiB", 64 << 20, 64},
        {"load, one in each of 32 pages", 512 << 10, 16384}, {"load, one in each of 512 pages", 8 << 20, 16384}, {"load, one in each of 4096 pages", 64 << 20, 16384}};
    for (size_t i = 0; i < sizeof walks / sizeof *walks; ++i) ROW(walks[i].name, chase(area, walks[i].size, walks[i].step));
    munmap(area, 64 << 20);

    ROW("load behind a store with a late address", load_past_store());
    ROW("objects, text, dictionaries, one round", everyday());
    int bypass = 0; size_t size = sizeof bypass;
    if (!sysctlbyname("hw.optional.arm.FEAT_SSBS", &bypass, &size, NULL, 0) && bypass) {
        uint64_t before; __asm__ volatile("mrs %0, S3_3_C4_C2_6" : "=r"(before));
        printf("%-46s %s\n", "this thread may load past older stores (SSBS)", before >> 12 & 1 ? "yes" : "NO");
        static const char *const names[2][2] = {{"load behind a late store, not allowed", "objects, text, dictionaries, not allowed"}, {"load behind a late store, allowed", "objects, text, dictionaries, allowed"}};
        for (int on = 0; on < 2; ++on) { set_bypass(on); ROW(names[on][0], load_past_store()); ROW(names[on][1], everyday()); }
        set_bypass(before >> 12 & 1);
    }
    static uint64_t own[16] __attribute__((aligned(128)));
    uint64_t x = 1;
    ROW("atomic add, own cache line", TIMED(10, 100000, for (int i = 0; i < 100000; ++i) __asm__ volatile("ldaddal %0, %0, [%1]" : "+r"(x) : "r"(own) : "memory")));
    ROW("compare and swap, own cache line", TIMED(10, 100000, for (int i = 0; i < 100000; ++i) __asm__ volatile("casal %0, %0, [%1]" : "+r"(x) : "r"(own) : "memory")));
#if __has_feature(ptrauth_calls)
    uint64_t p = (uint64_t)own;
    ROW("sign and check a pointer", TIMED(10, 100000, for (int i = 0; i < 10000; ++i) __asm__ volatile(TEN("pacda %0, %1\nautda %0, %1\n") : "+r"(p) : "r"(x))));
#endif
    NSObject *object = [NSObject new];
    ROW("Objective-C call, retain and release", TIMED(10, 100000, for (int i = 0; i < 100000; ++i) { CFRetain((__bridge CFTypeRef)object); CFRelease((__bridge CFTypeRef)object); }));
    ROW("Objective-C message", TIMED(10, 100000, for (int i = 0; i < 100000; ++i) (void)[object hash]));
    void *volatile block;
    ROW("malloc and free, 64 bytes", TIMED(10, 100000, for (int i = 0; i < 100000; ++i) { block = malloc(64); free(block); }));
    enum { COPY = 16 << 20 }; char *from = malloc(COPY), *to = malloc(COPY); memset(from, 1, COPY); memset(to, 1, COPY);
    printf("%-46s %9.1f GB/s\n", "copy, 16 MiB", 1 / TIMED(5, COPY, memcpy(to, from, COPY); KEEP(to)));
    printf("%-46s %9.1f GB/s\n", "clear, 16 MiB", 1 / TIMED(5, COPY, memset(to, 0, COPY); KEEP(to)));
    free(from); free(to);

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    ROW("system call, smallest (getppid)", TIMED(10, 20000, for (int i = 0; i < 20000; ++i) syscall(SYS_getppid)));
#pragma clang diagnostic pop
    mach_port_t port; mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &port); mach_port_insert_right(mach_task_self(), port, port, MACH_MSG_TYPE_MAKE_SEND);
    ROW("mach message to ourselves, sent and received", TIMED(10, 5000, for (int i = 0; i < 5000; ++i) {
        struct { mach_msg_header_t head; char space[64]; } m = {.head = {.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0), .msgh_size = sizeof(mach_msg_header_t), .msgh_remote_port = port}};
        mach_msg(&m.head, MACH_SEND_MSG | MACH_RCV_MSG, sizeof(mach_msg_header_t), sizeof m, port, 0, 0); }));
    struct ping q = {.count = 3000}; pthread_t other;
    semaphore_create(mach_task_self(), &q.there, SYNC_POLICY_FIFO, 0); semaphore_create(mach_task_self(), &q.back, SYNC_POLICY_FIFO, 0);
    pthread_create(&other, NULL, pong, &q);
    static double trip[3000];
    for (int i = 0; i < q.count; ++i) { const uint64_t t = now_ns(); semaphore_signal(q.there); semaphore_wait(q.back); trip[i] = now_ns() - t; }
    pthread_join(other, NULL); qsort(trip, q.count, sizeof *trip, by_size);
    ROW("wake a thread and be woken, middle", trip[q.count / 2]); ROW("the same, slowest of 100", trip[q.count * 99 / 100]);
    // What is taken away from a thread that only computes: every pause above 1 us within half a second.
    uint64_t lost = 0, most = 0, pauses = 0; const uint64_t start = now_ns();
    for (uint64_t t = start, u; t - start < 500000000; t = u) { u = now_ns(); if (u - t > 1000) { lost += u - t; most = MAX(most, u - t); ++pauses; } }
    printf("%-46s %9.2f %% (%llu pauses in 0.5 s, longest %.0f us)\n", "taken from a thread that only computes", lost / 5e6, pauses, most / 1e3);
    printf("%-46s %9.0f MHz\n", "clock of this core at the end", clock_mhz());
    return process ? main_thread_ssbs(process) : 0;
}
