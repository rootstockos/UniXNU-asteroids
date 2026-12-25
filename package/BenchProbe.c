// SPDX-License-Identifier: BSD-2-Clause-Patent
// The kernel side of BenchProbe.h (lab images only).
#include <sys/param.h>
#include <sys/kauth.h>
#include <sys/proc.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include "BenchProbe.h"
#include "TouchLog.h"
#include "AudioPlays.h"
#include "WakeUps.h"
#include "BootResetLab.h"

struct bench_kernel *native_bench;

extern volatile uint32_t *native_adreno_perf;            // NativeAdrenoSubmit.h: rows of 16 from [0], processes of 54 words from [1320]
extern volatile uint32_t native_gpu_dcvs[15], native_gpu_windows[8];
extern volatile int32_t *native_gpu_thermal;
extern volatile uint32_t native_cpufreq_throttle[9];
extern volatile uint32_t native_legacy_direct[14], native_touch_hid_reports, native_hid_input_command;
extern volatile uint32_t native_panel_early;             // AsteroidsBacklight.cpp
extern int asteroids_panel_early_counts(char *text, size_t size);
extern bool sheng_buttons_press(uint32_t mask, uint32_t ms);
// ThreadCounters.c
extern void bench_counters_expire(void);
extern int bench_counters_sysctl SYSCTL_HANDLER_ARGS;
// BootReset.c
extern int boot_reset_probe(char *text, unsigned size), boot_reset_mark_bootloader(char *text, unsigned size);
extern int boot_reset_watchdog(uint32_t seconds, char *text, unsigned size), boot_reset_watchdog_off(char *text, unsigned size), boot_reset_watchdog_check(char *text, unsigned size);

uint64_t bench_now_ns(void) {
	uint64_t ns = 0;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns;
}

void bench_frame(bool shown) {
	struct bench_kernel *b = native_bench;
	if (!b) {
		return;
	}
	uint32_t *count = shown ? &b->s.presents : &b->s.submits;
	uint64_t *ring = shown ? b->s.present_ns : b->s.submit_ns;
	const uint32_t n = __atomic_load_n(count, __ATOMIC_RELAXED);
	ring[n % BENCH_FRAMES] = bench_now_ns();
	__atomic_store_n(count, n + 1, __ATOMIC_RELEASE);
}

// From gpuTimeFences, one caller at a time, also in the GPU's interrupt.
void bench_job(uint64_t submitted, uint64_t finished) {
	struct bench_kernel *b = native_bench;
	if (!b) {
		return;
	}
	const uint32_t n = __atomic_load_n(&b->s.jobs, __ATOMIC_RELAXED);
	absolutetime_to_nanoseconds(submitted, &b->s.job_ns[n % BENCH_JOBS][0]);
	absolutetime_to_nanoseconds(finished, &b->s.job_ns[n % BENCH_JOBS][1]);
	__atomic_store_n(&b->s.jobs, n + 1, __ATOMIC_RELEASE);
}

// The touch thread's round: takes a waiting gesture, then one step of the running one.
int bench_round(bool real_finger, int32_t *x, int32_t *y) {
	struct bench_kernel *b = native_bench;
	if (!b) {
		return BENCH_KEEP;
	}
	const uint64_t now = bench_now_ns();
	__atomic_store_n(&b->round_ns, now, __ATOMIC_RELAXED);
	const uint32_t state = __atomic_load_n(&b->state, __ATOMIC_ACQUIRE);
	if (state == BENCH_READY) {
		bench_player_start(&b->player, &b->request);
		b->s.gesture_points = 0;
		b->s.gesture_result = BENCH_NONE;
		b->s.gesture_start_ns = b->s.gesture_end_ns = 0;
		__atomic_store_n(&b->state, BENCH_RUNNING, __ATOMIC_RELEASE);
	} else if (state != BENCH_RUNNING) {
		return BENCH_KEEP;
	}
	const int step = bench_player_step(&b->player, now, real_finger, x, y);
	if (step == BENCH_CONTACT) {
		if (!b->s.gesture_points++) {
			b->s.gesture_start_ns = now;
		}
	} else {
		b->s.gesture_end_ns = now;
		b->s.gesture_result = step == BENCH_LOST ? BENCH_REAL_FINGER : BENCH_DONE;
		__atomic_store_n(&b->state, BENCH_IDLE, __ATOMIC_RELEASE);
	}
	return step;
}

static bool pinned(struct bench_kernel *b) {
	return b && bench_now_ns() < __atomic_load_n(&b->pin_until, __ATOMIC_ACQUIRE);
}
uint32_t bench_gpu_pin(void) {
	struct bench_kernel *b = native_bench;
	return pinned(b) ? b->pin_gpu : 0;
}
uint32_t bench_cpu_pin(unsigned domain) {
	struct bench_kernel *b = native_bench;
	if (domain == 0) {
		bench_counters_expire();         // the governor asks in every window
	}
	if (domain > 2 || !pinned(b) || (native_gpu_thermal && native_gpu_thermal[4] > BENCH_CPU_RELEASE_C * 1000)) {
		return 0;
	}
	return b->pin_cpu[domain];
}

bool bench_governor_held(struct bench_governor *g) {
	struct bench_kernel *b = native_bench;
	if (!b || bench_now_ns() >= __atomic_load_n(&b->governor_until, __ATOMIC_ACQUIRE)) {
		return false;
	}
	*g = b->governor;                    // half written for one window at worst: the governor makes any values safe
	return true;
}

static int bench_touch_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
	struct bench_kernel *b = native_bench;
	struct bench_touch t;
	if (!kauth_cred_issuser(kauth_cred_get())) {
		return EPERM;
	}
	if (!b || !req->newptr || req->newlen != sizeof t) {
		return EINVAL;
	}
	int error = SYSCTL_IN(req, &t, sizeof t);
	if (error) {
		return error;
	}
	if (!bench_touch_valid(&t)) {
		return EINVAL;
	}
	if (t.kind == BENCH_KEY) {
		if (t.x1 == BENCH_KEY_HOME) {
			native_hid_input_command = 1;    // the HID driver looks about once a second
			return 0;
		}
		return sheng_buttons_press((uint32_t)t.x1, t.ms) ? 0 : ENXIO;
	}
	if (bench_now_ns() - __atomic_load_n(&b->round_ns, __ATOMIC_RELAXED) > 1000000000ull) {
		return ENXIO;                        // the touch thread does not report
	}
	uint32_t idle = BENCH_IDLE;
	if (!__atomic_compare_exchange_n(&b->state, &idle, BENCH_FILLING, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
		return EBUSY;
	}
	b->request = t;
	b->s.gesture++;
	__atomic_store_n(&b->state, BENCH_READY, __ATOMIC_RELEASE);
	return 0;
}

static int bench_pin_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
	struct bench_kernel *b = native_bench;
	struct bench_pin p;
	if (!kauth_cred_issuser(kauth_cred_get())) {
		return EPERM;
	}
	if (!b || !req->newptr || req->newlen != sizeof p) {
		return EINVAL;
	}
	int error = SYSCTL_IN(req, &p, sizeof p);
	if (error) {
		return error;
	}
	if (!bench_pin_valid(&p)) {
		return EINVAL;
	}
	__atomic_store_n(&b->pin_until, 0, __ATOMIC_RELEASE);
	b->pin_gpu = p.gpu_mhz;
	for (unsigned d = 0; d < 3; ++d) {
		b->pin_cpu[d] = p.cpu_mhz[d];
	}
	if (p.lease_ms) {
		__atomic_store_n(&b->pin_until, bench_now_ns() + (uint64_t)p.lease_ms * 1000000, __ATOMIC_RELEASE);
	}
	return 0;
}

static int bench_governor_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
	struct bench_kernel *b = native_bench;
	struct bench_governor g;
	if (!kauth_cred_issuser(kauth_cred_get())) {
		return EPERM;
	}
	if (!b || !req->newptr || req->newlen != sizeof g) {
		return EINVAL;
	}
	int error = SYSCTL_IN(req, &g, sizeof g);
	if (error) {
		return error;
	}
	if (!bench_governor_valid(&g)) {
		return EINVAL;
	}
	__atomic_store_n(&b->governor_until, 0, __ATOMIC_RELEASE);
	if (!bench_governor_off(&g)) {
		b->governor = g;
		__atomic_store_n(&b->governor_until, bench_now_ns() + (uint64_t)g.lease_ms * 1000000, __ATOMIC_RELEASE);
	}
	return 0;
}

static int bench_stats_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
	struct bench_kernel *b = native_bench;
	if (!kauth_cred_issuser(kauth_cred_get())) {
		return EPERM;
	}
	if (!b || req->newptr) {
		return EINVAL;
	}
	if (!req->oldptr) {
		return SYSCTL_OUT(req, NULL, sizeof(struct bench_stats));
	}
	struct bench_stats *s = kalloc_data(sizeof *s, Z_WAITOK | Z_ZERO);
	if (!s) {
		return ENOMEM;
	}
	const uint32_t presents = __atomic_load_n(&b->s.presents, __ATOMIC_ACQUIRE);
	const uint32_t submits = __atomic_load_n(&b->s.submits, __ATOMIC_ACQUIRE);
	const uint32_t jobs = __atomic_load_n(&b->s.jobs, __ATOMIC_ACQUIRE);
	*s = b->s;
	s->jobs = jobs;
	s->presents = presents;                      // so the ring holds at least these
	s->submits = submits;
	s->version = BENCH_VERSION;
	s->size = sizeof *s;
	s->now_ns = bench_now_ns();
	s->gesture_state = __atomic_load_n(&b->state, __ATOMIC_ACQUIRE);
	s->touch_reports = native_touch_hid_reports;
	for (unsigned i = 0; i < 14; ++i) {
		s->display[i] = native_legacy_direct[i];
	}
	s->gpu_level = native_gpu_dcvs[1];
	s->gpu_changes = native_gpu_dcvs[2];
	for (unsigned i = 0; i < 8; ++i) {
		s->gpu_windows[i] = native_gpu_windows[i];
	}
	for (unsigned i = 0; native_gpu_thermal && i < 16; ++i) {
		s->thermal[i] = native_gpu_thermal[i];
	}
	for (unsigned i = 0; i < 9; ++i) {
		s->cpu_throttle[i] = native_cpufreq_throttle[i];
	}
	if (pinned(b)) {
		s->pin_until_ns = b->pin_until;
		s->pin_gpu_mhz = b->pin_gpu;
		for (unsigned d = 0; d < 3; ++d) {
			s->pin_cpu_mhz[d] = b->pin_cpu[d];
		}
	}
	const uint64_t until = __atomic_load_n(&b->governor_until, __ATOMIC_ACQUIRE);
	const bool held = s->now_ns < until;
	s->governor = held ? b->governor : b->boot_governor;
	s->governor.lease_ms = held ? (uint32_t)((until - s->now_ns) / 1000000) : 0;
	const volatile uint32_t *perf = native_adreno_perf;
	for (unsigned i = 0; perf && i < 32; ++i) {
		s->passes[i] = perf[i];
	}
	for (unsigned r = 0; perf && r < 8; ++r) {
		const volatile uint32_t *q = perf + 1320 + 54 * r;
		struct bench_process *p = &s->processes[r];
		uint32_t name[5];
		for (unsigned i = 0; i < 5; ++i) {
			name[i] = q[1 + i];
		}
		p->pid = q[0];
		memcpy(p->name, name, sizeof name);
		p->name[sizeof p->name - 1] = 0;
		p->jobs = q[6]; p->us = q[7]; p->over8 = q[8]; p->over16 = q[9]; p->longest = q[10];
	}
	const int error = SYSCTL_OUT(req, s, sizeof *s);
	kfree_data(s, sizeof *s);
	return error;
}

// start-guard=SECONDS (BootResetLab.h has the states): only for images that run with nobody at the phone.
extern void IOSleep(unsigned ms);
extern kern_return_t kernel_thread_start_priority(thread_continue_t continuation, void *parameter, int priority, thread_t *thread);
#define START_GUARD_PRIORITY 95                 // MAXPRI_KERNEL, as the watchdog's own thread
extern volatile uint32_t boot_reset_stop;       // BootReset.c: no more pings
extern volatile uint32_t boot_reset_ask;        // BootReset.c: after a panic, ask for the restart
extern int boot_reset_watchdog_taken(void);
static uint32_t guard_state, guard_seconds;
static uint64_t guard_from;

static bool guard_move(uint32_t from, uint32_t to) {
	return __atomic_compare_exchange_n(&guard_state, &from, to, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}

static void guard_thread(void *parameter, wait_result_t result) {
#pragma unused(parameter, result)
	uint64_t fired = 0;
	for (;; IOSleep(1000)) {
		const uint64_t now = bench_now_ns();
		if (fired) {
			if (now - fired < START_GUARD_GRACE * NSEC_PER_SEC) {
				continue;
			}
			__atomic_store_n(&guard_state, START_GUARD_HELD, __ATOMIC_SEQ_CST);
			boot_reset_stop = 1;
			printf("ASTEROIDS START GUARD: still running %u s after the order: %s\n", START_GUARD_GRACE,
			    boot_reset_watchdog_taken() ? "no more watchdog pings, the hardware restarts the phone within half a minute" : "the watchdog is NOT armed, nothing more to do");
			return;
		}
		if (now - guard_from >= guard_seconds * NSEC_PER_SEC && guard_move(START_GUARD_WAITING, START_GUARD_FIRED)) {
			fired = now;
			printf("ASTEROIDS START GUARD: FIRED: no ssh login in %u s, restart into the bootloader ordered\n", guard_seconds);
		} else if (__atomic_load_n(&guard_state, __ATOMIC_SEQ_CST) != START_GUARD_WAITING) {
			return;
		}
	}
}

// refused: the restart cell is not marked. A restart would then start the other system.
static void guard_arm(int refused) {
	uint32_t seconds = 0;
	thread_t thread;
	if (!PE_parse_boot_argn("start-guard", &seconds, sizeof seconds) || !seconds) {
		return;
	}
	if (refused || seconds < START_GUARD_MIN || seconds > START_GUARD_MAX) {
		printf("ASTEROIDS START GUARD: NOT armed: %s\n", refused ? "the restart cell is not marked" : "start-guard takes 60 to 3600 seconds");
		return;
	}
	guard_seconds = seconds;
	guard_from = bench_now_ns();
	__atomic_store_n(&guard_state, START_GUARD_WAITING, __ATOMIC_SEQ_CST);
	if (kernel_thread_start_priority(guard_thread, NULL, START_GUARD_PRIORITY, &thread) != KERN_SUCCESS) {
		__atomic_store_n(&guard_state, START_GUARD_OFF, __ATOMIC_SEQ_CST);
		printf("ASTEROIDS START GUARD: NOT armed: no thread\n");
		return;
	}
	thread_deallocate(thread);
	printf("ASTEROIDS START GUARD: armed: %u s for the first ssh login\n", seconds);
}

static int guard_end(const char *who) {
	if (guard_move(START_GUARD_WAITING, START_GUARD_ENDED)) {
		printf("ASTEROIDS START GUARD: ended by %s after %llu s\n", who, (bench_now_ns() - guard_from) / NSEC_PER_SEC);
	}
	if (__atomic_load_n(&guard_state, __ATOMIC_SEQ_CST) < START_GUARD_FIRED) {
		return 0;
	}
	printf("ASTEROIDS START GUARD: %s came too late, the restart is on its way\n", who);
	return EBUSY;
}
// end of the start guard (tests/run.sh takes it from here)

static int start_guard_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
	if (!kauth_cred_issuser(kauth_cred_get())) {
		return EPERM;
	}
	if (req->newptr) {
		int32_t value = 0;
		if (req->newlen != sizeof value) {
			return EINVAL;
		}
		int error = SYSCTL_IN(req, &value, sizeof value);
		if (error || value) {
			return error ? error : EINVAL;
		}
		char who[MAXCOMLEN + 1] = "";
		proc_selfname(who, sizeof who);
		if ((error = guard_end(who))) {
			return error;
		}
	}
	const int32_t now = (int32_t)__atomic_load_n(&guard_state, __ATOMIC_SEQ_CST);
	return SYSCTL_OUT(req, &now, sizeof now);
}

// mark-bootloader=1: every restart of this run ends in the bootloader, however it comes about, unless the cell cannot be written.
// panic-restart=1 with it: the watchdog from here on, so that a panic or a hang restarts the phone half a minute later. Only with a marked cell
// that was read back: a restart into iOS could go round for ever. `phone panic-restart off` ends it.
// panic-restart=2: the same, and after a panic the kernel asks for the restart itself once the log holds it (BootReset.c, ask_after_panic).
void boot_lab_early(void) {
	uint32_t on = 0, watch = 0;
	char text[160] = "";
	int refused = -1, armed = 0;
	if (PE_parse_boot_argn("mark-bootloader", &on, sizeof on) && on == 1) {
		refused = boot_reset_mark_bootloader(text, sizeof text);
		printf("ASTEROIDS BOOT RESET: %s: %s\n", refused ? "NOT marked" : "marked", text);
	}
	if (PE_parse_boot_argn("panic-restart", &watch, sizeof watch) && (watch == 1 || watch == 2)) {
		if (refused) {
			printf("ASTEROIDS PANIC RESTART: NOT armed: the restart cell is not marked\n");
		} else {
			armed = !boot_reset_watchdog(UINT32_MAX, text, sizeof text);
			boot_reset_ask = armed && watch == 2;
			printf("ASTEROIDS PANIC RESTART: %s: %s\n", armed ? "armed" : "NOT armed", text);
		}
	}
	if (!armed) {   // the loader may have armed it
		boot_reset_watchdog_off(text, sizeof text);
		printf("ASTEROIDS PANIC RESTART: %s\n", text);
	}
	guard_arm(refused);
}

// Without CTLFLAG_LOCKED: the kernel lets one caller in at a time.
static int boot_reset_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
	struct boot_reset_answer a = {0};
	int32_t order = 0;
	if (!kauth_cred_issuser(kauth_cred_get())) {
		return EPERM;
	}
	if (req->newptr) {
		if (req->newlen != sizeof order) {
			return EINVAL;
		}
		const int error = SYSCTL_IN(req, &order, sizeof order);
		if (error) {
			return error;
		}
	}
	switch (order) {
	case 0:
		if (req->newptr) {
			return EINVAL;
		}
		if (!req->oldptr) {
			break;                       // only the size is asked for
		}
		a.refused = boot_reset_probe(a.text, sizeof a.text);
		break;
	case BOOT_RESET_MARK:
		a.refused = boot_reset_mark_bootloader(a.text, sizeof a.text);
		break;
	case BOOT_RESET_WATCHDOG_ON:
		a.refused = boot_reset_watchdog(UINT32_MAX, a.text, sizeof a.text);
		break;
	case BOOT_RESET_WATCHDOG_OFF:
		a.refused = boot_reset_watchdog_off(a.text, sizeof a.text);
		break;
	case BOOT_RESET_WATCHDOG_CHECK:
		a.refused = boot_reset_watchdog_check(a.text, sizeof a.text);
		break;
	default:
		return EINVAL;
	}
	if (order) {
		printf("ASTEROIDS BOOT RESET: order %d by pid %d: %d, %s\n", order, proc_selfpid(), a.refused, a.text);
	}
	return SYSCTL_OUT(req, &a, sizeof a);
}

/* Compressed scanout (GopFramebuffer NativeScanUbwc.h): 0 off, 1 on, or 1 with other register values in the bits above. The compositor's
 * driver asks at its start whether it is on at all; from then on 0 and 1 change what the display fetches, from one frame to the next. */
extern volatile uint32_t native_scan_ubwc_setting __attribute__((weak_import));
static int ubwc_scanout_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
	if (!&native_scan_ubwc_setting) {
		return ENOTSUP;
	}
	if (req->newptr) {
		uint32_t value = 0;
		if (!kauth_cred_issuser(kauth_cred_get())) {
			return EPERM;
		}
		if (req->newlen != sizeof value) {
			return EINVAL;
		}
		int error = SYSCTL_IN(req, &value, sizeof value);
		if (error) {
			return error;
		}
		if (value & 0xff00000e) {
			return EINVAL;
		}
		native_scan_ubwc_setting = value;
	}
	uint32_t now = native_scan_ubwc_setting;
	return SYSCTL_OUT(req, &now, sizeof now);
}

/* One frame shown linear and compressed, and the display mixer's signature of each (GopFramebuffer NativeScanUbwc.h has the words). Writing 1
 * runs it, with kern.ubwc_scanout 0 and a copied frame on the screen; reading gives the last result as text, one line per picture shown, and
 * the counters of the [UBWC SCAN] row. */
extern void native_display_scan_check(uint32_t *out) __attribute__((weak_import));
extern volatile uint32_t native_scan_ubwc_stats[16] __attribute__((weak_import));
static int ubwc_scan_check_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
	static uint32_t words[44], busy;
	static const char *const codes[6] = {"done", "not-available", "switch-is-on", "no-still-frame", "no-compressed-copy", "register-refused"};
	static const char *const steps[6] = {"linear", "moved", "0x101a", "0x1012", "0x101e", "linear-again"};
	static const char *const verdicts[3] = {"unknown", "equal", "different"};
	if (!&native_display_scan_check || !&native_scan_ubwc_stats) {
		return ENOTSUP;
	}
	if (req->newptr) {
		uint32_t value = 0;
		if (!kauth_cred_issuser(kauth_cred_get())) {
			return EPERM;
		}
		if (req->newlen != sizeof value) {
			return EINVAL;
		}
		int error = SYSCTL_IN(req, &value, sizeof value);
		if (error || value != 1) {
			return error ? error : EINVAL;
		}
		if (__atomic_exchange_n(&busy, 1, __ATOMIC_ACQUIRE)) {
			return EBUSY;
		}
		memset(words, 0, sizeof words);
		native_display_scan_check(words);
		__atomic_store_n(&busy, 0, __ATOMIC_RELEASE);
		return 0;
	}
	char text[900];
	int at = scnprintf(text, sizeof text, "run %u %s frame %u control %x mixers %x %x %x %x", words[1], words[1] ? codes[words[0] % 6] : "never",
	    words[7], words[2], words[3], words[4], words[5], words[6]);
	for (unsigned i = 0; i < 6 && words[1] && !words[0]; ++i) {
		const uint32_t *s = words + 8 + 6 * i;
		at += scnprintf(text + at, sizeof text - (size_t)at, "\n%s %s signature %08x settled %u errors %x underrun %u", steps[i], verdicts[s[5] % 3],
		    s[2], s[1] == 2, s[3], s[4]);
	}
	const volatile uint32_t *c = native_scan_ubwc_stats;
	at += scnprintf(text + at, sizeof text - (size_t)at, "\nstate %x set %x frames %u switches %u older %u errors %u last %x underruns %u changed %u",
	    c[0], native_scan_ubwc_setting, c[5], c[6], c[10], c[11], c[12], c[14], c[13]);
	return SYSCTL_OUT(req, text, (size_t)at + 1);
}

// The panel's sleep out at iOS's power request (PanelSwitch.h): 1 or 0.
static int panel_early_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
	if (req->newptr) {
		uint32_t value = 0;
		if (!kauth_cred_issuser(kauth_cred_get())) {
			return EPERM;
		}
		if (req->newlen != sizeof value) {
			return EINVAL;
		}
		int error = SYSCTL_IN(req, &value, sizeof value);
		if (error || value > 1) {
			return error ? error : EINVAL;
		}
		native_panel_early = value;
	}
	uint32_t now = native_panel_early;
	return SYSCTL_OUT(req, &now, sizeof now);
}

// What came of it, as text.
static int panel_early_counts_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
	char text[256];
	asteroids_panel_early_counts(text, sizeof text);
	return req->newptr ? EPERM : SYSCTL_OUT(req, text, strlen(text) + 1);
}

/* Picture times for iOS (GopFramebuffer NativePictureTime.h): how many microseconds after each picture iOS starts its next frame, 0 off. The
 * compositor asks at its start whether there are reports at all, so 0 to another value and back needs a restart of the UI; a value in use
 * can be changed at any time. */
extern volatile uint32_t native_picture_time_us __attribute__((weak_import));
static int picture_time_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
	if (!&native_picture_time_us) {
		return ENOTSUP;
	}
	if (req->newptr) {
		uint32_t value = 0;
		if (!kauth_cred_issuser(kauth_cred_get())) {
			return EPERM;
		}
		if (req->newlen != sizeof value) {
			return EINVAL;
		}
		int error = SYSCTL_IN(req, &value, sizeof value);
		if (error || value > 8000) {
			return error ? error : EINVAL;
		}
		native_picture_time_us = value;
	}
	uint32_t now = native_picture_time_us;
	return SYSCTL_OUT(req, &now, sizeof now);
}

/* The DDR's performance mode (MemVotes.h): 1 on, 0 off, both until the next boot. Reads as a line of text with what was last sent. */
extern int native_ddr_perf_set(uint32_t on) __attribute__((weak_import));
extern int native_ddr_perf_text(char *row, size_t size) __attribute__((weak_import));
static int ddr_perf_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
	if (!&native_ddr_perf_set || !&native_ddr_perf_text) {
		return ENOTSUP;
	}
	if (req->newptr) {
		uint32_t value = 0;
		if (!kauth_cred_issuser(kauth_cred_get())) {
			return EPERM;
		}
		if (req->newlen != sizeof value) {
			return EINVAL;
		}
		int error = SYSCTL_IN(req, &value, sizeof value);
		if (!error) {
			error = native_ddr_perf_set(value);
		}
		if (error) {
			return error;
		}
	}
	char row[120];
	const int n = native_ddr_perf_text(row, sizeof row);
	return n > 0 ? SYSCTL_OUT(req, row, (size_t)n + 1) : ENOTSUP;
}

/* The GPU clock's rest between small jobs (GpuDcvs.h): 1 on, 0 off, both until the next boot. Reads as a line of text with its counts. */
extern volatile uint32_t native_gpu_rest __attribute__((weak_import));
extern int native_gpu_rest_text(char *text, size_t size) __attribute__((weak_import));
static int gpu_rest_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
	if (!&native_gpu_rest || !&native_gpu_rest_text) {
		return ENOTSUP;
	}
	if (req->newptr) {
		uint32_t value = 0;
		if (!kauth_cred_issuser(kauth_cred_get())) {
			return EPERM;
		}
		if (req->newlen != sizeof value) {
			return EINVAL;
		}
		const int error = SYSCTL_IN(req, &value, sizeof value);
		if (error || value > 1) {
			return error ? error : EINVAL;
		}
		native_gpu_rest = value;
	}
	char text[160];
	const int n = native_gpu_rest_text(text, sizeof text);
	return n > 0 && n < (int)sizeof text ? SYSCTL_OUT(req, text, (size_t)n + 1) : ENOTSUP;
}

/* ui-points: the [UI SIZE] row of the boot log (BootLog.c), live: display clock, underruns, frames, registers that differ. Read only. */
extern int boot_log_ui_size(char *row, size_t size) __attribute__((weak_import));
static int ui_size_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
	char row[300];
	const int n = &boot_log_ui_size ? boot_log_ui_size(row, sizeof row) : 0;
	return n ? SYSCTL_OUT(req, row, (size_t)n + 1) : ENOTSUP;
}

/* The last sounds, times and loudness (AudioPlays.h). Read only; needs the audio service. */
extern const ShengAudioDiag *sheng_audio_diag(void) __attribute__((weak_import));
static int audio_plays_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
	const ShengAudioDiag *d = &sheng_audio_diag ? sheng_audio_diag() : NULL;
	if (!d) {
		return ENOTSUP;
	}
	char text[1700];
	const uint8_t *page = (const uint8_t *)d - SHENG_AUDIO_DIAG_OFFSET;
	const int n = audio_plays_text((const ShengAudioVolume *)(page + SHENG_AUDIO_VOLUME_OFFSET), (const ShengAudioTiming *)(page + SHENG_AUDIO_TIMING_OFFSET), text, sizeof text);
	return req->newptr ? EPERM : SYSCTL_OUT(req, text, (size_t)n + 1);
}

/* What interrupts the CPUs, their idle time and the battery (WakeUps.h). Read only. The battery values are the last ones the DSP answered:
 * reading them here asks for nothing. */
extern uint64_t armcpu_spi_count(uint32_t intid) __attribute__((weak_import));
extern volatile uint32_t armcpu_core_timer[8] __attribute__((weak_import)), armcpu_core_sgi[8] __attribute__((weak_import));
extern uint64_t sheng_cpu_idle_mach(int cpu) __attribute__((weak_import));
extern volatile int32_t native_battery_stats[16] __attribute__((weak_import)), native_charger_stats[16] __attribute__((weak_import));
extern volatile int32_t native_battery_raw[10] __attribute__((weak_import));
extern volatile uint64_t native_battery_refreshed __attribute__((weak_import));
static uint64_t wakeups_us(uint64_t mach) {
	uint64_t ns = 0;
	absolutetime_to_nanoseconds(mach, &ns);
	return ns / 1000;
}
static int wakeups_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
	if (!kauth_cred_issuser(kauth_cred_get())) {
		return EPERM;
	}
	if (req->newptr) {
		return EINVAL;
	}
	if (!&armcpu_spi_count || !&armcpu_core_timer || !&armcpu_core_sgi || !&sheng_cpu_idle_mach) {
		return ENOTSUP;
	}
	char *text = kalloc_data(WAKE_UPS_TEXT, Z_WAITOK | Z_ZERO);
	if (!text) {
		return ENOMEM;
	}
	struct wake_ups w = {.battery = {-1, -1, 0, 0}, .charge = {-999999, 0}, .usb = {-1, -1, -1}};
	if (&native_battery_stats) {
		for (int i = 0; i < 3; i++) {
			w.battery[i] = native_battery_stats[1 + i];
		}
		w.battery[3] = native_battery_stats[5] & 15;
		w.charge[1] = native_battery_stats[4];
		w.refreshes = native_battery_stats[6];
	}
	if (&native_battery_raw && w.refreshes) {
		w.charge[0] = native_battery_raw[9];
	}
	if (&native_charger_stats) {
		w.usb[0] = native_charger_stats[6];
		w.usb[1] = native_charger_stats[7];
		w.usb[2] = native_charger_stats[4];
	}
	if (&native_battery_refreshed) {
		w.gauge_us = wakeups_us(native_battery_refreshed);
	}
	w.now_us = wakeups_us(mach_absolute_time());
	for (int c = 0; c < 8; c++) {
		w.idle_us[c] = wakeups_us(sheng_cpu_idle_mach(c));
		w.timer[c] = armcpu_core_timer[c];
		w.ipi[c] = armcpu_core_sgi[c];
	}
	const int n = wake_ups_text(&w, armcpu_spi_count, text, WAKE_UPS_TEXT);
	const int error = SYSCTL_OUT(req, text, (size_t)n + 1);
	kfree_data(text, WAKE_UPS_TEXT);
	return error;
}

/* The GPU's SMMU faults (Adreno740 NativeAdrenoFaultLog.h), as text that starts with their count. At the end, whether the rings and fences are
 * closed to GPU programs, and the mark: the last word of the power-up page, 0 unless a program could write there (nm-gpubench private_pages). */
extern volatile uint32_t native_adreno_faults[12], native_adreno_private_pages;
extern uint32_t asteroids_gpu_page_mark(void);
static int gpu_faults_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
	if (!kauth_cred_issuser(kauth_cred_get())) {
		return EPERM;
	}
	if (req->newptr) {
		return EINVAL;
	}
	const volatile uint32_t *f = native_adreno_faults;
	char text[240];
	const int n = scnprintf(text, sizeof text, "%u faults: writes %u refused %u by-the-CP %u more-than-one %u; last fsr=%x far=%x:%08x fsynr=%x pid=%d; "
	    "pages %s mark %x", f[0], f[1], f[2], f[3], f[4], f[5], f[7], f[6], f[8], (int)f[9], native_adreno_private_pages ? "private" : "open",
	    asteroids_gpu_page_mark());
	return SYSCTL_OUT(req, text, (size_t)n + 1);
}

/* kern.touch_log (TouchLog.h). The memory comes with the first order and stays; nothing is written to it while the time is over. */
static struct touch_log *touch_log;
static uint32_t touch_log_busy, touch_log_order;

void touch_log_note(uint8_t flags, const uint8_t *frame) {
	struct touch_log *log = __atomic_load_n(&touch_log, __ATOMIC_ACQUIRE);
	if (!log || !log->until_ns) {
		return;
	}
	struct touch_log_frame f = {.ns = bench_now_ns(), .flags = flags};
	touch_log_parse(&f, frame);
	touch_log_add(log, &touch_log_busy, &f);
}

static int touch_log_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
	if (!kauth_cred_issuser(kauth_cred_get())) {
		return EPERM;
	}
	if (req->newptr) {
		uint32_t seconds = 0, idle = 0;
		if (req->newlen != sizeof seconds) {
			return EINVAL;
		}
		const int error = SYSCTL_IN(req, &seconds, sizeof seconds);
		if (error || seconds > TOUCH_LOG_MAX_S) {
			return error ? error : EINVAL;
		}
		if (!__atomic_compare_exchange_n(&touch_log_order, &idle, 1, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
			return EBUSY;
		}
		struct touch_log *log = touch_log;
		if (log) {
			__atomic_store_n(&log->until_ns, 0, __ATOMIC_SEQ_CST);
			while (__atomic_load_n(&touch_log_busy, __ATOMIC_SEQ_CST)) {
				delay(100);
			}
			bzero(log, sizeof *log);
		} else if (seconds && (log = kalloc_data(sizeof *log, Z_WAITOK | Z_ZERO))) {
			__atomic_store_n(&touch_log, log, __ATOMIC_RELEASE);
		}
		if (log && seconds) {
			__atomic_store_n(&log->until_ns, bench_now_ns() + (uint64_t)seconds * 1000000000, __ATOMIC_SEQ_CST);
		}
		__atomic_store_n(&touch_log_order, 0, __ATOMIC_RELEASE);
		return log || !seconds ? 0 : ENOMEM;
	}
	if (!touch_log) {
		return ENXIO;                        // never turned on
	}
	if (!req->oldptr) {
		return SYSCTL_OUT(req, NULL, sizeof(struct touch_log));
	}
	struct touch_log *copy = kalloc_data(sizeof *copy, Z_WAITOK | Z_ZERO);
	if (!copy) {
		return ENOMEM;
	}
	const uint32_t count = __atomic_load_n(&touch_log->count, __ATOMIC_ACQUIRE);
	*copy = *touch_log;                          // the oldest frame may be half overwritten by now; the program leaves it out
	copy->count = count;
	copy->version = TOUCH_LOG_VERSION;
	copy->size = sizeof *copy;
	copy->now_ns = bench_now_ns();
	const int error = SYSCTL_OUT(req, copy, sizeof *copy);
	bzero(copy, sizeof *copy);
	kfree_data(copy, sizeof *copy);
	return error;
}

static void add(const char *name, int access, int (*handler) SYSCTL_HANDLER_ARGS) {
	struct sysctl_oid *oid = kalloc_type(struct sysctl_oid, Z_WAITOK | Z_ZERO | Z_NOFAIL);
	oid->oid_parent = &sysctl__kern_children;
	oid->oid_number = OID_AUTO;
	oid->oid_kind = CTLTYPE_OPAQUE | CTLFLAG_OID2 | access;
	oid->oid_name = name;
	oid->oid_handler = handler;
	oid->oid_fmt = "S";
	oid->oid_descr = "";
	oid->oid_version = SYSCTL_OID_VERSION;
	sysctl_register_oid(oid);
}

void bench_start(void) {
	if (native_bench) {
		return;
	}
	struct bench_kernel *b = kalloc_data(sizeof *b, Z_WAITOK | Z_ZERO);
	if (!b) {
		return;
	}
	__atomic_store_n(&native_bench, b, __ATOMIC_RELEASE);
	add("bench_touch", CTLFLAG_LOCKED | CTLFLAG_WR, bench_touch_sysctl);
	add("bench_pin", CTLFLAG_LOCKED | CTLFLAG_WR, bench_pin_sysctl);
	add("bench_governor", CTLFLAG_LOCKED | CTLFLAG_WR, bench_governor_sysctl);
	add("bench_stats", CTLFLAG_LOCKED | CTLFLAG_RD, bench_stats_sysctl);
	add("bench_counters", CTLFLAG_LOCKED | CTLFLAG_RW, bench_counters_sysctl);
	add("touch_log", CTLFLAG_RW, touch_log_sysctl);
	add("boot_reset", CTLFLAG_RW, boot_reset_sysctl);
	add("start_guard", CTLFLAG_RW, start_guard_sysctl);
	add("ubwc_scanout", CTLFLAG_RW, ubwc_scanout_sysctl);
	add("ui_size", CTLFLAG_RD, ui_size_sysctl);
	add("ubwc_scan_check", CTLFLAG_RW, ubwc_scan_check_sysctl);
	add("picture_time", CTLFLAG_RW, picture_time_sysctl);
	add("panel_early", CTLFLAG_RW, panel_early_sysctl);
	add("panel_early_counts", CTLFLAG_RD, panel_early_counts_sysctl);
	add("ddr_perf", CTLFLAG_RW, ddr_perf_sysctl);
	add("audio_plays", CTLFLAG_RD, audio_plays_sysctl);
	add("wakeups", CTLFLAG_RD, wakeups_sysctl);
	add("gpu_rest", CTLFLAG_RW, gpu_rest_sysctl);
	add("gpu_faults", CTLFLAG_LOCKED | CTLFLAG_RD, gpu_faults_sysctl);
	printf("ASTEROIDS BENCH: kern.bench_touch, kern.bench_pin, kern.bench_governor, kern.bench_stats, kern.bench_counters, kern.boot_reset, kern.start_guard, kern.ubwc_scanout, kern.picture_time, kern.panel_early, kern.ddr_perf, kern.ui_size, kern.audio_plays, kern.wakeups, kern.gpu_rest, kern.gpu_faults (lab image)\n");
}
