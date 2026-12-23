// SPDX-License-Identifier: BSD-2-Clause-Patent
// The kernel side of ThreadCounters.h (lab images only). The way to the registers and the guard follow UniXNU-sheng's
// BootSpringBoardProfile.h (MIT).
//
// Two halves with different rights:
// - An order visits every core as an ordinary thread and sets its counters up there. Every register that will ever be read is tried in
//   that visit. If the system refuses one, the exception ends in "refused" (thread-counters.patch, sleh.c) and that core is left alone.
// - The hook runs on the way into and out of the kernel. On the way in the kernel has not yet read what the app's exception was, and a
//   second exception would overwrite it. So the hook reads counters only on a core whose visit ended in "ready", and changes none.
#ifndef COUNTS_EL1_TEST
#include <sys/param.h>
#include <sys/kauth.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/thread.h>
#include <mach/mach_time.h>
#endif
#include "ThreadCounters.h"

#ifndef COUNTS_EL1_TEST
// thread-counters.patch has the real ones. A kernel without it gets these: a missing weak symbol would not link on arm64e.
#define STAND_IN __attribute__((weak, visibility("hidden")))
STAND_IN volatile uint32_t lab_counts_patch;             // 1 with the patch
STAND_IN void (*lab_count_hook)(unsigned entering_app);
STAND_IN uintptr_t lab_msr_range[3];
STAND_IN bool lab_visit_cpu(__unused int cpu) { return false; }
STAND_IN uint64_t lab_thread_kernel_time(void) { return 0; }
extern int cpu_number(void);
extern boolean_t ml_set_interrupts_enabled(boolean_t enable);
#endif

extern uint32_t lab_counts_setup(const uint16_t events[COUNTS_EVENTS], uint64_t found[2]);
extern uint32_t lab_counts_stop(const uint16_t events[COUNTS_EVENTS], const uint64_t found[2]);
extern void lab_counts_read(uint32_t values[COUNTS_VALUES]);
extern const char lab_counts_first[], lab_counts_last[], lab_counts_refused[];

// app code only (bit 31: not the kernel) in every counter, so it does not matter where in the kernel they are read.
#define EACH(X) X(0) X(1) X(2) X(3) X(4) X(5)
#define WRITE_EVENT(n) "  ldrh w4, [x0, #2*" #n "]\n  orr w4, w4, w5\n  msr PMEVTYPER" #n "_EL0, x4\n"
#define CHECK_EVENT(n) "  ldrh w4, [x0, #2*" #n "]\n  orr w4, w4, w5\n  mrs x2, PMEVTYPER" #n "_EL0\n  cmp x2, x4\n  b.ne 6f\n"
#define TRY_COUNTER(n) "  mrs x2, PMEVCNTR" #n "_EL0\n"
__asm__(
".text\n.p2align 2\n"
".globl _lab_counts_first\n_lab_counts_first:\n"
".globl _lab_counts_setup\n_lab_counts_setup:\n"
"  hint #34\n"                                                                 // bti c
"  mrs x2, ID_AA64DFR0_EL1\n  ubfx x2, x2, #8, #4\n  cbz x2, 2f\n  cmp x2, #15\n  b.eq 2f\n"
"  mrs x3, PMCR_EL0\n  mrs x6, PMCNTENSET_EL0\n  mrs x2, PMINTENSET_EL1\n"
"  stp x3, x6, [x1]\n"
"  ubfx x7, x3, #11, #5\n  cmp x7, #6\n  b.lo 5f\n"
"  cbnz x2, 4f\n"                                                              // somebody waits for overflows
"  tbz x3, #0, 1f\n  tst x6, #0x7fffffff\n  b.ne 4f\n"                         // events are being counted; the cycle counter alone may run
"1: mov w2, #-1\n  msr PMCNTENCLR_EL0, x2\n  mov w5, #0x80000000\n"
EACH(WRITE_EVENT)
"  msr PMCCFILTR_EL0, x5\n  isb\n"
EACH(CHECK_EVENT)
"  mrs x2, PMCCFILTR_EL0\n  cmp x2, x5\n  b.ne 6f\n"
"  mov w2, #0x3f\n  orr w2, w2, w5\n  msr PMCNTENSET_EL0, x2\n"
"  mov x4, #0x3e\n  bic x4, x3, x4\n  orr x4, x4, #1\n  orr x4, x4, #0x40\n  msr PMCR_EL0, x4\n  isb\n"   // on, cycles 64 bits wide, nothing reset
"  mrs x4, PMCNTENSET_EL0\n  cmp x4, x2\n  b.ne 6f\n"
"  mrs x4, PMCR_EL0\n  tbz x4, #0, 6f\n"
EACH(TRY_COUNTER)
"  mrs x2, PMCCNTR_EL0\n"
"  mov w0, #1\n  ret\n"
"2: mov w0, #2\n  ret\n"
"4: mov w0, #4\n  ret\n"
"5: mov w0, #5\n  ret\n"
"6: mov w2, #-1\n  msr PMCNTENCLR_EL0, x2\n  bic x3, x3, #6\n  msr PMCR_EL0, x3\n  msr PMCNTENSET_EL0, x6\n  isb\n  mov w0, #6\n  ret\n"
// Off first and back to what was found, then the look back: 1, or 6 if somebody changed the settings in between (the numbers mean nothing).
".globl _lab_counts_stop\n_lab_counts_stop:\n"
"  hint #34\n  mov w5, #0x80000000\n"
"  mrs x8, PMCR_EL0\n  mrs x9, PMCNTENSET_EL0\n"
"  ldp x3, x6, [x1]\n  mov w2, #-1\n  msr PMCNTENCLR_EL0, x2\n  bic x3, x3, #6\n  msr PMCR_EL0, x3\n  msr PMCNTENSET_EL0, x6\n  isb\n"
"  tbz x8, #0, 7f\n  mov w4, #0x3f\n  orr w4, w4, w5\n  cmp x9, x4\n  b.ne 7f\n"
#define SAME_EVENT(n) "  ldrh w4, [x0, #2*" #n "]\n  orr w4, w4, w5\n  mrs x2, PMEVTYPER" #n "_EL0\n  cmp x2, x4\n  b.ne 7f\n"
EACH(SAME_EVENT)
"  mov w0, #1\n  ret\n"
"7: mov w0, #6\n  ret\n"
".globl _lab_counts_read\n_lab_counts_read:\n"
"  hint #34\n"
"  mrs x1, PMEVCNTR0_EL0\n  mrs x2, PMEVCNTR1_EL0\n  mrs x3, PMEVCNTR2_EL0\n  mrs x4, PMEVCNTR3_EL0\n  mrs x5, PMEVCNTR4_EL0\n"
"  mrs x6, PMEVCNTR5_EL0\n  mrs x7, PMCCNTR_EL0\n"
"  stp w1, w2, [x0]\n  stp w3, w4, [x0, #8]\n  stp w5, w6, [x0, #16]\n  str w7, [x0, #24]\n  ret\n"
".globl _lab_counts_last\n_lab_counts_last:\n"
".globl _lab_counts_refused\n_lab_counts_refused:\n  mov w0, #3\n  ret\n");
_Static_assert(COUNTS_READY == 1 && COUNTS_ABSENT == 2 && COUNTS_REFUSED == 3 && COUNTS_BUSY == 4 && COUNTS_FEW == 5 && COUNTS_CHANGED == 6 && COUNTS_EVENTS == 6,
    "the numbers in the assembly");

// A set-up that was refused on its way has perhaps begun to count: that is taken back, as far as the system lets it. found[0] is never 0
// once PMCR_EL0 was read with six counters in it, and before that nothing was written.
uint32_t lab_counts_try(const uint16_t events[COUNTS_EVENTS], uint64_t found[2]);
uint32_t lab_counts_try(const uint16_t events[COUNTS_EVENTS], uint64_t found[2]) {
	found[0] = found[1] = 0;
	const uint32_t status = lab_counts_setup(events, found);
	if (status == COUNTS_REFUSED && found[0]) {
		(void)lab_counts_stop(events, found);
	}
	return status;
}

#ifndef COUNTS_EL1_TEST
struct counts_kernel {
	struct counts_state s;
	uint32_t order;                              // never 0 while counting
	bool programmed;                             // the ready cores carry our settings
	uint64_t until;                              // mach_absolute_time
	struct counts_core core[COUNTS_CPUS];
	struct counts_stretch ring[COUNTS_RING];
};
static struct counts_kernel *counts;             // on the heap, __DATA is full; made by the first order and kept
static uint32_t counts_busy;

// Interrupts are off. Any thread, twice per visit to the kernel.
static void counts_hook(unsigned entering_app) {
	struct counts_kernel *k = counts;
	if (thread_tid(current_thread()) != k->s.tid) {
		return;
	}
	const unsigned cpu = (unsigned)cpu_number();
	if (cpu >= COUNTS_CPUS) {
		return;
	}
	struct counts_core *c = &k->core[cpu];
	if (!entering_app && c->order != k->order) {
		return;                                  // this stretch began before the order
	}
	const bool counted = k->s.status[cpu] == COUNTS_READY;
	uint32_t values[COUNTS_VALUES] = {0};
	if (counted) {
		lab_counts_read(values);
	}
	if (entering_app) {
		counts_begin(c, k->order, mach_absolute_time(), counted, values);
	} else {
		counts_end(c, k->ring, &k->s.count, k->order, cpu, mach_absolute_time(), lab_thread_kernel_time(), counted, values);
	}
}

static void counts_unhook(void) {
	__atomic_store_n(&lab_count_hook, NULL, __ATOMIC_SEQ_CST);
}

// The cores one after the other. A core that was visited after counts_unhook() has left the hook: it runs with interrupts off.
static void counts_off(struct counts_kernel *k) {
	counts_unhook();
	for (int cpu = 0; k->programmed && cpu < (int)COUNTS_CPUS; ++cpu) {
		const bool there = lab_visit_cpu(cpu);
		if (k->s.status[cpu] != COUNTS_READY) {
			continue;
		}
		uint32_t status = COUNTS_NOT_REACHED;
		if (there) {
			const boolean_t was = ml_set_interrupts_enabled(FALSE);
			status = lab_counts_stop(k->s.events, k->s.found[cpu]);
			(void)ml_set_interrupts_enabled(was);
		}
		k->s.status[cpu] = status;
	}
	(void)lab_visit_cpu(-1);
	k->programmed = false;
	k->s.tid = 0;
}

static void counts_on(struct counts_kernel *k, const struct counts_order *o) {
	uint64_t lease = 0;
	memcpy(k->s.events, o->events, sizeof k->s.events);
	lab_msr_range[0] = (uintptr_t)lab_counts_first;
	lab_msr_range[2] = (uintptr_t)lab_counts_refused;
	__atomic_store_n(&lab_msr_range[1], (uintptr_t)lab_counts_last, __ATOMIC_SEQ_CST);
	k->programmed = true;
	for (int cpu = 0; cpu < (int)COUNTS_CPUS; ++cpu) {
		k->s.status[cpu] = COUNTS_NOT_REACHED;
		if (!lab_visit_cpu(cpu)) {
			continue;
		}
		uint64_t id;
		const boolean_t was = ml_set_interrupts_enabled(FALSE);
		__asm__ volatile("mrs %0, MIDR_EL1" : "=r"(id));
		const uint32_t status = lab_counts_try(k->s.events, k->s.found[cpu]);
		(void)ml_set_interrupts_enabled(was);
		k->s.cpu_id[cpu] = (uint32_t)id;
		k->s.status[cpu] = status;
	}
	(void)lab_visit_cpu(-1);
	k->s.count = 0;
	k->order = k->order == UINT32_MAX ? 1 : k->order + 1;
	k->s.tid = o->tid;
	nanoseconds_to_absolutetime((uint64_t)o->lease_ms * NSEC_PER_MSEC, &lease);
	k->until = mach_absolute_time() + lease;
	__atomic_store_n(&lab_count_hook, counts_hook, __ATOMIC_SEQ_CST);
}

// From the CPU governor's thread, every window: an order whose asker is gone ends by itself. The counters' settings stay until the next
// order; nothing reads them.
void bench_counters_expire(void);
void bench_counters_expire(void) {
	struct counts_kernel *k = __atomic_load_n(&counts, __ATOMIC_ACQUIRE);
	if (k && lab_count_hook != NULL && mach_absolute_time() > k->until) {
		counts_unhook();
	}
}

int bench_counters_sysctl SYSCTL_HANDLER_ARGS;
int bench_counters_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
	if (!kauth_cred_issuser(kauth_cred_get())) {
		return EPERM;
	}
	if (!lab_counts_patch) {
		return ENOTSUP;                          // a kernel without thread-counters.patch, or without the guard
	}
	struct counts_order o;
	int error = 0;
	if (req->newptr) {
		if (req->newlen != sizeof o) {
			return EINVAL;
		}
		error = SYSCTL_IN(req, &o, sizeof o);
		if (error) {
			return error;
		}
		if (!counts_order_valid(&o)) {
			return EINVAL;
		}
	}
	uint32_t idle = 0;
	if (!__atomic_compare_exchange_n(&counts_busy, &idle, 1, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
		return EBUSY;
	}
	struct counts_kernel *k = counts;
	if (req->newptr) {
		if (!k && o.tid) {
			k = kalloc_data(sizeof *k, Z_WAITOK | Z_ZERO);
			if (!k) {
				error = ENOMEM;
				goto out;
			}
			__atomic_store_n(&counts, k, __ATOMIC_RELEASE);
		}
		if (k) {
			counts_off(k);
			if (o.tid) {
				counts_on(k, &o);
			}
		}
	} else if (!k) {
		error = ENXIO;                           // no order yet
	} else {
		struct counts_state s = k->s;
		uint64_t left = 0;
		const uint64_t now = mach_absolute_time();
		s.version = COUNTS_VERSION;
		s.size = sizeof s;
		s.ring = COUNTS_RING;
		s.count = __atomic_load_n(&k->s.count, __ATOMIC_ACQUIRE);
		if (lab_count_hook != NULL && now < k->until) {
			absolutetime_to_nanoseconds(k->until - now, &left);
		} else {
			s.tid = 0;
		}
		s.lease_ms = (uint32_t)(left / NSEC_PER_MSEC);
		error = SYSCTL_OUT(req, &s, sizeof s);
		if (!error) {
			error = SYSCTL_OUT(req, k->ring, sizeof k->ring);
		}
		if (!error) {
			const uint32_t after = __atomic_load_n(&k->s.count, __ATOMIC_ACQUIRE);
			error = SYSCTL_OUT(req, &after, sizeof after);
		}
	}
out:
	__atomic_store_n(&counts_busy, 0, __ATOMIC_RELEASE);
	return error;
}
#endif
