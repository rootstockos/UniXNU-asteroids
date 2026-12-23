// SPDX-License-Identifier: MIT
// asteroids: UniXNU/UniXNU-sheng 965460a package/BootReset.c, with boot_reset_watchdog_off added, for the iOS 27 source storage runtime (build-sheng-source-storage.py).
// Board glue for BootResetCore.h: PSCI feature probe, a read-only look at the PMIC arbiter and the reboot-reason cell, and the guarded
// "restart into fastboot" (boot argument sheng-autoreset=<seconds>, see BootLog.c). Nothing here runs without BootLog's boot arguments.
#include <kern/thread.h>
#include <machine/machine_routines.h>
#include <string.h>
#include <IOKit/IOLib.h>
#include <kern/sched.h>
#include <kern/startup.h>
#include <pexpert/pexpert.h>
#include "BootResetCore.h"
#include "BootResetLab.h"

// Physical windows from the sheng devicetree (spmi@c400000 reg, reg-names core/chnls/obsrvr/cnfg).
enum {SpmiCore = 0xc400000, SpmiCoreSize = 0x3000, SpmiObsrvr = 0xc440000, SpmiChnls = 0xc500000, SpmiCnfg = 0xc42d000, SpmiCnfgSize = 0x4000};
enum {PsciVersion = 0x84000000u, PsciFeatures = 0x8400000au, PsciSystemReset = 0x84000009u, PsciSystemReset2_32 = 0x84000012u,
      PsciSystemReset2_64 = 0xc4000012u};

// SMCCC call with two arguments; x0 comes back, and x1 and x2 in more (the Gunyah watchdog's status reports the time since the last ping in x2).
static uint64_t smc2(uint64_t fid, uint64_t a1, uint64_t a2, uint64_t more[2]) {
  register uint64_t x0 __asm__("x0") = fid, x1 __asm__("x1") = a1, x2 __asm__("x2") = a2, x3 __asm__("x3") = 0;
  __asm__ volatile("smc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3) :: "memory", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13",
                   "x14", "x15", "x16", "x17");
  if (more) {more[0] = x1; more[1] = x2;}
  return x0;
}

static uint64_t psci(uint64_t fid, uint64_t a1) {
  register uint64_t x0 __asm__("x0") = fid, x1 __asm__("x1") = a1, x2 __asm__("x2") = 0, x3 __asm__("x3") = 0;
  __asm__ volatile("smc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3) :: "memory", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13",
                   "x14", "x15", "x16", "x17");
  return x0;
}

// ml_io_map hands out permanent mappings (io_submap, KMA_PERMANENT) that ml_io_unmap cannot free: its kmem_free on kernel_map panics with the
// map lock held (int-105 hung launchd that way). Mappings that are unmapped again must be unmappable ones (flags 7 = VM_WIMG_IO).
extern vm_offset_t ml_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, uint32_t flags);
static volatile uint32_t *map(uint64_t phys, uint64_t size) {return (volatile uint32_t *)ml_io_map_unmappable((vm_offset_t)phys, (vm_size_t)size, 7);}
// The mapping covers whole kernel pages and the pointer keeps the window's offset inside the first one (cnfg 0xc42d000 is 4 KiB but not
// 16 KiB aligned): unmap from the page start, or vm_map_delete panics on a 16 KiB kernel.
static void unmap(volatile uint32_t *va, uint64_t size) {
  const vm_offset_t off = (vm_offset_t)va & PAGE_MASK;
  ml_io_unmap((vm_offset_t)va - off, round_page((vm_size_t)size + off));
}

struct reset_maps {
  struct br_arbiter a;
  struct br_found f;
  volatile uint32_t *obs, *chn;
  uint64_t obs_size, chn_size;
  int find;   // br_find's result, -1 before it ran
};
static void unmap_all(struct reset_maps *m) {
  if (m->a.core) unmap(m->a.core, SpmiCoreSize);
  if (m->a.cnfg) unmap(m->a.cnfg, SpmiCnfgSize);
  if (m->obs) unmap(m->obs, m->obs_size);
  if (m->chn) unmap(m->chn, m->chn_size);
  memset(m, 0, sizeof *m);
}
// Maps the arbiter, finds the SDAM's APID and maps its observer (and, when asked, read/write) channels. 0 = ready.
static int open_maps(struct reset_maps *m, int want_write) {
  memset(m, 0, sizeof *m);
  m->find = -1;
  m->a.ee = 0;   // qcom,ee = <0>
  m->a.core = map(SpmiCore, SpmiCoreSize);
  m->a.cnfg = map(SpmiCnfg, SpmiCnfgSize);
  if (!m->a.core || !m->a.cnfg) return 1;
  m->find = br_find(&m->a, &m->f);
  if (m->find) return 2;
  m->obs_size = ((uint64_t)BR_OBS_APID_STRIDE * ((uint64_t)m->f.apid + 1) + 0xfff) & ~0xfffull;
  m->obs = map(SpmiObsrvr, m->obs_size);
  if (!m->obs) return 3;
  if (want_write) {
    m->chn_size = (uint64_t)BR_CHNL_APID_STRIDE * ((uint64_t)m->f.apid + 1);
    m->chn = map(SpmiChnls, m->chn_size);
    if (!m->chn) return 4;
  }
  return 0;
}

// The arbiter and the SDAM cell, read only. Fills text; returns 0 when the cell can be written (version known, APID found, owned by this EE).
int boot_reset_probe(char *text, unsigned cap) {
  const uint64_t ver = psci(PsciVersion, 0);
  const int64_t f_reset = (int64_t)psci(PsciFeatures, PsciSystemReset), f2_32 = (int64_t)psci(PsciFeatures, PsciSystemReset2_32),
                f2_64 = (int64_t)psci(PsciFeatures, PsciSystemReset2_64);
  struct reset_maps m;
  uint8_t cell = 0xff;
  int open_rc = open_maps(&m, 0), read_rc = -1;
  if (!open_rc) read_rc = br_read8(m.obs, &m.a, m.f.apid, BR_REBOOT_CELL, &cell);
  const int writable = !open_rc && !read_rc && m.f.owner == m.a.ee;
  snprintf(text, cap, "psci v%x reset=%lld reset2_32=%lld reset2_64=%lld | spmi v%08x apids=%u open=%d find=%d apid=%d owner=%d sdam48=%02x read=%d ok=%d",
           (unsigned)ver, (long long)f_reset, (long long)f2_32, (long long)f2_64, m.a.core ? m.f.version : 0, m.a.core ? m.f.apids : 0, open_rc,
           m.find, m.find ? -1 : m.f.apid, m.find ? -1 : m.f.owner, cell, read_rc, writable);
  unmap_all(&m);
  return writable ? 0 : 1;
}

// Writes "bootloader" into the reboot-reason cell and verifies it, without restarting. Done once early in an unattended run, it sends every
// later restart to fastboot: the timed one below, a watchdog bite, or a long press of the power key.
static uint32_t cell_marked;   // the last try to write "bootloader" was read back
int boot_reset_mark_bootloader(char *text, unsigned cap) {
  cell_marked = 0;
  struct reset_maps m;
  uint8_t before = 0xff, after = 0xff;
  int rc = open_maps(&m, 1);
  if (rc) {snprintf(text, cap, "mark refused: open=%d find=%d", rc, m.find); unmap_all(&m); return rc;}
  if (m.f.owner != m.a.ee) {snprintf(text, cap, "mark refused: apid %d is owned by EE %d", m.f.apid, m.f.owner); unmap_all(&m); return 5;}
  rc = br_set_bootloader(m.obs, m.chn, &m.a, m.f.apid, &before, &after);
  snprintf(text, cap, "mark: cell %02x -> %02x rc=%d", before, after, rc);
  unmap_all(&m);
  cell_marked = !rc;
  return rc ? 10 + rc : 0;
}

// The hypervisor's watchdog (Gunyah, SMCCC vendor hypervisor calls 5 control, 6 status, 7 ping, 8 set time in ms, as Linux gunyah_wdt
// uses them). An unattended run arms it with BOOT_RESET_WATCHDOG_SECONDS and pings it from its own thread until <deadline> seconds after the start, then
// stops pinging: the hypervisor restarts the tablet even when the kernel hangs or panics, and the cell above makes that restart fastboot.
enum {GunyahWdtControl = 0x86000005u, GunyahWdtStatus = 0x86000006u, GunyahWdtPing = 0x86000007u, GunyahWdtSetTime = 0x86000008u,
      GunyahWdtEnable = 3, GunyahWdtDisable = 2, GunyahWdtTimeoutMs = BOOT_RESET_WATCHDOG_SECONDS * 1000};
_Static_assert(GunyahWdtTimeoutMs <= 32000 && BOOT_RESET_PING_SECONDS * 5 <= BOOT_RESET_WATCHDOG_SECONDS, "a time the hypervisor knows, and four pings in a row may fail");
volatile int32_t boot_reset_wdt_stats[4];   // [0] status call result, [1] set-time result, [2] enable result, [3] pings sent
static uint32_t wdt_deadline;
static uint32_t wdt_threads;    // running now
static uint64_t wdt_last_ping;  // mach_absolute_time
static uint32_t wdt_longest;    // ms between two pings by the hypervisor's clock, which also counts what this kernel's clock might not
enum {GunyahWdtLateMs = BOOT_RESET_PING_SECONDS * 1000 + 2000};
static void wdt_measure(void) {
  uint64_t answer[2] = {0};
  if (smc2(GunyahWdtStatus, 0, 0, answer) || answer[1] <= wdt_longest) return;
  wdt_longest = answer[1] < UINT32_MAX ? (uint32_t)answer[1] : UINT32_MAX;
  if (wdt_longest > GunyahWdtLateMs) IOLog("ASTEROIDS PANIC RESTART: %u ms without a ping, the longest so far; at %d the hardware restarts\n", wdt_longest, GunyahWdtTimeoutMs);
}
extern unsigned panic_active(void);
// The panic screen takes panic()'s place in an image: it writes the message here and stops only the core that panicked. XNU's own panic state is
// then never set, so without a look at the text this thread would go on from another core and the restart would never come.
extern char boot_progress_panic_text[2048] __attribute__((weak_import));
static int panicked(void) {
  return panic_active() || (&boot_progress_panic_text && *(volatile char *)boot_progress_panic_text != 0);
}
// Set around a register access that may never come back (a stuck bus stops one core, not this thread): no pings, so the watchdog bites.
volatile uint32_t boot_reset_hold;
// No more pings, for good (the start guard). Not the word above: whoever read a register sets that one back to 0.
volatile uint32_t boot_reset_stop;
// panic-restart=2: after a panic this thread itself asks for an ordinary restart, as soon as the log on flash holds the panic. It sends no more
// pings before it asks, so whatever goes wrong here ends as without it: the watchdog bites BOOT_RESET_WATCHDOG_SECONDS after the last ping.
// The core that panicked stands still for good, with interrupts off and with every lock it held. So nothing here may take a lock (no printf, no
// IOLog, no mapping, no look at the restart cell: it was read back when it was marked), and nothing may wait for that core.
extern volatile uint32_t boot_log_state __attribute__((weak_import)), boot_log_rounds __attribute__((weak_import)), boot_log_errors __attribute__((weak_import));
enum {BootLogWrites = 2,        // boot_log_state
      // The round that is running now may have begun before the panic. The next one has it, and is on flash when the one after that is counted.
      PanicAskRounds = 3,
      PanicAskWaitS = 18,       // with a ping up to BOOT_RESET_PING_SECONDS old this ends before the bite
      PanicAskPollMs = 500};
_Static_assert(PanicAskWaitS + BOOT_RESET_PING_SECONDS + 2 * PanicAskPollMs / 1000 < BOOT_RESET_WATCHDOG_SECONDS, "asked before the bite, or not at all");
volatile uint32_t boot_reset_ask;   // set by boot_lab_early, only with a marked cell and an armed watchdog
char boot_reset_ask_text[112];      // for the log's pages (BootLog.c)
static void ask_after_panic(uint64_t f) {
  if (!boot_reset_ask || !cell_marked || !wdt_deadline || boot_reset_wdt_stats[2]) return;
  if (__atomic_exchange_n(&boot_reset_ask, 0, __ATOMIC_SEQ_CST) != 1) return;   // once
  if (!&boot_log_rounds || boot_log_state != BootLogWrites) {   // then the screen is the only place that shows the panic: leave it there
    strlcpy(boot_reset_ask_text, "no restart asked for: no log is written; left to the watchdog", sizeof boot_reset_ask_text);
    return;
  }
  const uint32_t rounds = boot_log_rounds, errors = boot_log_errors;
  const uint64_t start = mach_absolute_time();
  strlcpy(boot_reset_ask_text, "the kernel asks for a restart when this page is on flash; the watchdog stays armed", sizeof boot_reset_ask_text);
  while (boot_log_rounds - rounds < PanicAskRounds) {
    if (boot_log_state != BootLogWrites || boot_log_errors != errors || (mach_absolute_time() - start) / f >= PanicAskWaitS) {
      strlcpy(boot_reset_ask_text, "no restart asked for: the log did not get to flash; left to the watchdog", sizeof boot_reset_ask_text);
      return;
    }
    IOSleep(PanicAskPollMs);
  }
  IOSleep(PanicAskPollMs);   // the writer now sleeps between two rounds
  const int64_t rc = (int64_t)psci(PsciSystemReset, 0);
  snprintf(boot_reset_ask_text, sizeof boot_reset_ask_text, "the restart was refused (%lld); left to the watchdog", (long long)rc);
}
static void wdt_thread(void *arg, wait_result_t wr) {
  (void)arg; (void)wr;
  uint64_t f = 0; __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f)); if (!f) f = 19200000;
  const uint64_t start = mach_absolute_time();
  int pinged = 0;
  __atomic_add_fetch(&wdt_threads, 1, __ATOMIC_RELAXED);
  while ((mach_absolute_time() - start) / f < wdt_deadline) {
    if (panicked() || boot_reset_stop) break;   // no more pings: the hypervisor restarts the phone BOOT_RESET_WATCHDOG_SECONDS after the last one
    if (!boot_reset_hold) {
      if (pinged) wdt_measure();
      smc2(GunyahWdtPing, 0, 0, NULL);
      pinged = 1;
      __atomic_store_n(&wdt_last_ping, mach_absolute_time(), __ATOMIC_RELAXED);
      boot_reset_wdt_stats[3] = boot_reset_wdt_stats[3] + 1;
    }
    IOSleep(BOOT_RESET_PING_SECONDS * 1000);
  }
  __atomic_sub_fetch(&wdt_threads, 1, __ATOMIC_RELAXED);
  if (panicked() && !boot_reset_stop) ask_after_panic(f);
}
// The loader's watchdog (uefi-asteroids, BOOT_GUARD): it may run already when this kernel starts. Until boot_lab_early has decided it is pinged
// from here, for BOOT_RESET_HANDOVER_SECONDS at most: a start that is slow lives, a start that stops is restarted all the same.
static uint32_t wdt_loader;   // 1 pinged here for a while, 2 for good: it cannot be switched off
static void wdt_loader_thread(void *arg, wait_result_t wr) {
  (void)arg; (void)wr;
  for (unsigned s = 0;; s += BOOT_RESET_PING_SECONDS) {
    const uint32_t how = __atomic_load_n(&wdt_loader, __ATOMIC_SEQ_CST);
    if (!how || (how == 1 && s >= BOOT_RESET_HANDOVER_SECONDS) || panicked() || boot_reset_stop) return;
    if (!boot_reset_hold) smc2(GunyahWdtPing, 0, 0, NULL);
    IOSleep(BOOT_RESET_PING_SECONDS * 1000);
  }
}
// The hypervisor does not say whether it runs. One that runs cannot have waited longer than its time, so an older ping means there is none. A
// younger one proves nothing: it may be the bootloader's, or the moment something switched the watchdog off. Pinging one that is off does no
// harm, and boot_lab_early arms its own or switches off either way. After an armed loader the last ping is the one at its end, moments ago, and
// the restart cell is marked already ("cell 04 -> 04").
static void wdt_from_loader(void) {
  uint64_t before[2] = {0};
  if (smc2(GunyahWdtStatus, 0, 0, before) != 0 || before[1] >= GunyahWdtTimeoutMs) return;
  smc2(GunyahWdtPing, 0, 0, NULL);
  wdt_loader = 1;
  thread_t thread;
  const int made = kernel_thread_start_priority(wdt_loader_thread, NULL, MAXPRI_KERNEL, &thread) == KERN_SUCCESS;
  if (made) thread_deallocate(thread);
  printf("ASTEROIDS PANIC RESTART: last ping %llu ms ago, perhaps the loader's watchdog: pinged until this kernel has decided%s\n", (unsigned long long)before[1], made ? "" : ", NO thread for it");
}
STARTUP(EARLY_BOOT, STARTUP_RANK_FIRST, wdt_from_loader);
int boot_reset_watchdog_off(char *text, unsigned cap);
// Also takes over one that runs, the loader's: its pings end only when the thread here has begun, and it is off for three calls in a row. When
// a step fails the watchdog is switched off, whoever armed it.
int boot_reset_watchdog(uint32_t deadline, char *text, unsigned cap) {
  uint64_t before[2] = {0}, set[2] = {0}, after[2] = {0};   // x1 and x2 of the answers
  const int64_t status = (int64_t)smc2(GunyahWdtStatus, 0, 0, before);
  boot_reset_wdt_stats[0] = (int32_t)status;
  if (status != 0) {snprintf(text, cap, "watchdog: status %lld, not armed", (long long)status); return 1;}
  wdt_deadline = deadline;
  thread_t thread;
  if (kernel_thread_start_priority(wdt_thread, NULL, MAXPRI_KERNEL, &thread) != KERN_SUCCESS) {
    const int off = boot_reset_watchdog_off(text, cap);
    snprintf(text, cap, "watchdog: no thread, not armed, off %d", off);
    return 3;
  }
  thread_deallocate(thread);
  const boolean_t interrupts = ml_set_interrupts_enabled(FALSE);
  smc2(GunyahWdtControl, GunyahWdtDisable, 0, NULL);
  boot_reset_wdt_stats[1] = (int32_t)smc2(GunyahWdtSetTime, GunyahWdtTimeoutMs, GunyahWdtTimeoutMs, set);
  boot_reset_wdt_stats[2] = boot_reset_wdt_stats[1] ? -1 : (int32_t)smc2(GunyahWdtControl, GunyahWdtEnable, 0, NULL);
  ml_set_interrupts_enabled(interrupts);
  if (boot_reset_wdt_stats[1] || boot_reset_wdt_stats[2]) {
    const int off = boot_reset_watchdog_off(text, cap);
    snprintf(text, cap, "watchdog: set time %d, enable %d, not armed, off %d", boot_reset_wdt_stats[1], boot_reset_wdt_stats[2], off);
    return 2;
  }
  __atomic_store_n(&wdt_loader, 0, __ATOMIC_SEQ_CST);
  // Only x0 and the status's x2 are documented; the rest is for the log, in case the hypervisor names the time it took.
  smc2(GunyahWdtStatus, 0, 0, after);
  snprintf(text, cap, "watchdog: armed %d, pings until %us, bite %d s later (last ping %llu ms ago; set %llx %llx, status %llx %llx)",
           boot_reset_wdt_stats[2], deadline, BOOT_RESET_WATCHDOG_SECONDS, (unsigned long long)before[1], (unsigned long long)set[0],
           (unsigned long long)set[1], (unsigned long long)after[0], (unsigned long long)after[1]);
  return 0;
}

// asteroids: armed here, so that only the thread above may ping it (BootWatchdogPolicy.c has a thread that pings without a look at panics).
int boot_reset_watchdog_taken(void);
int boot_reset_watchdog_taken(void) { return wdt_deadline != 0; }

// asteroids: lets the watchdog go again; its thread ends at its next look. If the hypervisor refuses, a healthy iOS must not be restarted for
// it: the loader's thread goes on for good, and so does the policy's (BootWatchdogPolicy.c), which pings from launchd's start on.
int boot_reset_watchdog_off(char *text, unsigned cap) {
  wdt_deadline = 0;
  const int64_t rc = (int64_t)smc2(GunyahWdtControl, GunyahWdtDisable, 0, NULL);
  if (__atomic_load_n(&wdt_loader, __ATOMIC_SEQ_CST)) __atomic_store_n(&wdt_loader, rc ? 2 : 0, __ATOMIC_SEQ_CST);
  snprintf(text, cap, "watchdog: off %lld", (long long)rc);
  return rc ? 1 : 0;
}

// asteroids: would `reboot_np` with RB_PANIC unmount the volumes now, and the panic end in a restart? Only looks. 0 = yes, 1 = no restart,
// 2 = no unmounting: a DEVELOPMENT kernel leaves both unmounts out while a core file is open (reboot_kernel, bsd/kern/kern_shutdown.c).
extern boolean_t kdp_has_polled_corefile(void);
int boot_reset_watchdog_check(char *text, unsigned cap) {
  const uint64_t last = __atomic_load_n(&wdt_last_ping, __ATOMIC_RELAXED);
  const uint32_t threads = __atomic_load_n(&wdt_threads, __ATOMIC_RELAXED);
  uint64_t ns = 0;
  if (last) absolutetime_to_nanoseconds(mach_absolute_time() - last, &ns);
  const uint64_t ms = last ? ns / 1000000 : UINT64_MAX;
  const int runs = boot_reset_watchdog_runs(wdt_deadline, boot_reset_wdt_stats[2], threads, boot_reset_wdt_stats[3], ms, boot_reset_hold != 0 || boot_reset_stop != 0, panicked());
  const int core = kdp_has_polled_corefile() != 0;
  snprintf(text, cap, "%swatchdog: %s, threads=%u pings=%d last=%lld ms ago longest=%u enable=%d hold=%u core=%d",
           core ? "core file open, a panic would NOT unmount the volumes; " : "", !wdt_deadline ? "not armed" : runs ? "armed and pinged" : "NOT pinged",
           threads, boot_reset_wdt_stats[3], last ? (long long)ms : -1, wdt_longest, boot_reset_wdt_stats[2], boot_reset_hold, core);
  return core ? 2 : runs ? 0 : 1;
}

// Writes "bootloader" into the reboot-reason cell, verifies it, then PSCI SYSTEM_RESET. Returns only when something refused (text says what);
// the cell is left as it was in every refusal before the write.
int boot_reset_bootloader(char *text, unsigned cap) {
  struct reset_maps m;
  uint8_t before = 0xff, after = 0xff;
  int rc = open_maps(&m, 1);
  if (rc) {
    snprintf(text, cap, "reset refused: open=%d find=%d", rc, m.find);
    unmap_all(&m);
    return rc;
  }
  if (m.f.owner != m.a.ee) {
    snprintf(text, cap, "reset refused: apid %d is owned by EE %d", m.f.apid, m.f.owner);
    unmap_all(&m);
    return 5;
  }
  rc = br_set_bootloader(m.obs, m.chn, &m.a, m.f.apid, &before, &after);
  snprintf(text, cap, "reset: cell %02x -> %02x rc=%d", before, after, rc);
  unmap_all(&m);
  if (rc) return 10 + rc;
  psci(PsciSystemReset, 0);
  return 99;   // SYSTEM_RESET returned
}
