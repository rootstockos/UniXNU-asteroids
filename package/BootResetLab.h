// SPDX-License-Identifier: BSD-2-Clause-Patent
// kern.boot_reset (lab images only, root only): the restart into the bootloader from the live access shell.
// A read gives the state of the power chip's restart cell and changes nothing. A write takes one of the orders below and answers in the same
// call. Nothing here restarts the phone: `live reboot-bootloader` asks iOS for that, after BOOT_RESET_MARK has answered 0.
#ifndef BOOT_RESET_LAB_H
#define BOOT_RESET_LAB_H
#include <stdint.h>

// The hypervisor takes at most 32 s: its times are 16 bits of milliseconds and the values above 0x8000 are reserved (Linux, gunyah_wdt.c). It
// answered 0 to 60000 on this phone, so its answer says nothing about that. sheng was restarted with 30 s.
enum { BOOT_RESET_WATCHDOG_SECONDS = 30, BOOT_RESET_PING_SECONDS = 5, BOOT_RESET_HANDOVER_SECONDS = 60 };
enum {
	BOOT_RESET_MARK = 1,            // write "bootloader" into the cell and read it back
	BOOT_RESET_WATCHDOG_ON = 2,     // arm the hypervisor's watchdog: a kernel that stops for BOOT_RESET_WATCHDOG_SECONDS is restarted
	BOOT_RESET_WATCHDOG_OFF = 3,
	BOOT_RESET_WATCHDOG_CHECK = 4,  // whether a panic asked for now would unmount the volumes first (no core file open) and end in a restart (armed, pinged); changes nothing
};
// kern.start_guard (int32, root only), with start-guard=SECONDS on the kernel command line: a start that no ssh login has reached by then is given
// up. Reads give the state, a write of 0 ends the guard (EBUSY: too late, it has fired). Two steps: at START_GUARD_FIRED LiveAccess.c runs
// `live reboot-bootloader`; if the phone still runs START_GUARD_GRACE seconds later the kernel stops the watchdog's pings.
enum {
	START_GUARD_OFF = 0,            // no such argument, or refused
	START_GUARD_WAITING = 1,
	START_GUARD_ENDED = 2,          // for good: a login, or `live start-guard off`
	START_GUARD_FIRED = 3,          // for good: the ordered restart is due
	START_GUARD_HELD = 4,           // the pings have stopped
};
enum { START_GUARD_MIN = 60, START_GUARD_MAX = 3600, START_GUARD_GRACE = 30 };
struct boot_reset_answer {
	int32_t refused;                // 0: the cell can be written (read), or the order was carried out and checked (write)
	char text[252];
};
// The answer to BOOT_RESET_WATCHDOG_CHECK. deadline: seconds after its start until which the thread pings, 0 when let go; enabled: what the
// hypervisor answered to the enabling, 0 = done; held: a register access keeps the pings back. The thread pings every
// BOOT_RESET_PING_SECONDS; 15 s without one is half of the time the hypervisor waits.
static inline int boot_reset_watchdog_runs(uint32_t deadline, int32_t enabled, uint32_t threads, int32_t pings, uint64_t ping_age_ms, int held, int panicked) {
	return deadline != 0 && enabled == 0 && threads != 0 && pings > 0 && ping_age_ms <= 15000 && !held && !panicked;
}
#endif
