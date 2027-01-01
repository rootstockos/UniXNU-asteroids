// SPDX-License-Identifier: MIT
// Diagnostic log on UFS (boot argument sheng-log=1): every 2 s the text the board page would show (the diagnostic page, the live
// banner, the GPU rows, a caught panic message) and the kernel message buffer are written to the last 32 MiB of userdata through
// NativeUfs's bounded log window, so a run can be read back afterwards (scripts/read-sheng-log.py over the Linux log reader).
//
// Window layout (4096-byte blocks): 0 header, 1..32 the kernel message buffer (oldest first), 33.. text slots of 8 blocks in a ring,
// then the export (version 3, int-150): the newest complete blob that user space handed over (boot_log_export_put: the Metal plugin's
// pipeline caches, so the next image can start with them) lies in NativeUfs's export region, the 256 MiB below the window, which the
// reader fetches on its own. Its two halves alternate, so the header always names a blob that is wholly on the medium. (Version 2 kept a
// 16 MiB area at the window's tail; the UI's pipeline caches outgrew it in int-148 and int-149.)
// The header is written last in each round, so a reader never trusts a slot or an export the header does not count yet.
#include <kern/thread.h>
#include <kern/clock.h>
#include <string.h>
#include <pexpert/pexpert.h>
#include <kern/misc_protos.h>
#include <IOKit/IOLib.h>

extern int native_ufs_log_open(uint64_t *, uint64_t *, const char **) __attribute__((weak_import));
extern int native_ufs_log_write(uint64_t, uint32_t, const void *) __attribute__((weak_import));
extern uint64_t native_ufs_export_blocks(void) __attribute__((weak_import));
extern int native_ufs_export_write(uint64_t, uint32_t, const void *) __attribute__((weak_import));
extern int native_ufs_log_sync(void) __attribute__((weak_import));
extern unsigned native_ufs_store_gpt_check(void) __attribute__((weak_import));
extern uint32_t cs_text_fixup_parsed __attribute__((weak_import));
extern uint32_t cs_text_fixup_applied __attribute__((weak_import));
extern char boot_progress_page_text[48][120] __attribute__((weak_import));
extern char boot_progress_banner_text[49][120] __attribute__((weak_import));
extern volatile unsigned boot_progress_banner_rows __attribute__((weak_import));
extern char boot_progress_ext[8][48] __attribute__((weak_import));
extern char boot_progress_ext_wide[2][112] __attribute__((weak_import));
extern char boot_progress_panic_text[2048] __attribute__((weak_import));
extern char boot_reset_ask_text[112] __attribute__((weak_import));
extern volatile uint32_t native_data_persist_state __attribute__((weak_import));
extern volatile uint32_t native_data_persist_header __attribute__((weak_import));
extern volatile uint32_t native_data_persist_gpt __attribute__((weak_import));
extern volatile uint32_t native_data_persist_gpt_after __attribute__((weak_import));
extern volatile uint64_t native_data_persist_pages __attribute__((weak_import));
extern volatile uint64_t native_data_persist_loaded __attribute__((weak_import));
extern volatile uint64_t native_data_persist_writes __attribute__((weak_import));
extern volatile uint64_t native_data_persist_syncs __attribute__((weak_import));
extern volatile uint64_t native_data_persist_errors __attribute__((weak_import));
extern volatile uint64_t native_data_persist_first_lba __attribute__((weak_import));
extern volatile int native_gpu_addon_files __attribute__((weak_import));
extern volatile int native_gpu_addon_written __attribute__((weak_import));
extern volatile int native_gpu_addon_same __attribute__((weak_import));
extern volatile int native_gpu_addon_failed __attribute__((weak_import));
extern volatile int native_gpu_addon_error __attribute__((weak_import));
extern volatile int native_gpu_addon_stage __attribute__((weak_import));
extern volatile int native_gpu_addon_status __attribute__((weak_import));
extern volatile int native_gpu_addon2_stage __attribute__((weak_import));
extern volatile int native_gpu_addon2_status __attribute__((weak_import));
extern volatile int native_gpu_addon3_stage __attribute__((weak_import));
extern volatile int native_gpu_addon4_stage __attribute__((weak_import));
extern volatile int native_gpu_addon4_status __attribute__((weak_import));
extern volatile int native_gpu_addon3_status __attribute__((weak_import));
extern volatile int native_cryptex_os_stage __attribute__((weak_import));
extern volatile int native_cryptex_os_status __attribute__((weak_import));
extern volatile int native_gestalt_cache_status __attribute__((weak_import));
extern volatile int native_ls_store_status __attribute__((weak_import));
extern volatile uint64_t native_data_persist_present __attribute__((weak_import));
extern volatile int native_staged_apps_stage __attribute__((weak_import));
extern volatile int32_t native_buttons_stats[10] __attribute__((weak_import));
extern volatile uint32_t native_buttons_presses[4] __attribute__((weak_import));
// The wall clock (ArmDTPlatform, QcomPmicRtc, the kernel's offset file on Data): see the RTC row below.
extern volatile int32_t armdt_platform_rtc_stats[5] __attribute__((weak_import)), qcom_pmic_rtc_stats[7] __attribute__((weak_import));
extern volatile int32_t native_rtc_offset_status[3] __attribute__((weak_import));
extern volatile int32_t native_backlight_stats[16] __attribute__((weak_import));
extern volatile int native_staged_apps_dirs __attribute__((weak_import));
extern volatile int native_staged_apps_files __attribute__((weak_import));
extern volatile int native_staged_apps_mib __attribute__((weak_import));
extern volatile int native_staged_apps_failed __attribute__((weak_import));
extern volatile int native_staged_apps_error __attribute__((weak_import));
extern char native_staged_apps_path[96] __attribute__((weak_import));
extern const char *boot_progress_tag(void) __attribute__((weak_import));
extern unsigned boot_ui_trace_role_rows(unsigned, char [][120], unsigned, unsigned) __attribute__((weak_import));
extern unsigned boot_kthread_blocked_rows(char [][120], unsigned) __attribute__((weak_import));
extern unsigned boot_kthread_cpu_rows(char [][120], unsigned) __attribute__((weak_import));
// ShengUfs: command, wait and root window statistics (NativeUfs.cpp native_ufs_stats_text) and the Data store's command times.
extern void native_ufs_stats_text(char *, size_t) __attribute__((weak_import));
extern volatile uint64_t native_ufs_store_rd_ops __attribute__((weak_import)), native_ufs_store_rd_ticks __attribute__((weak_import)),
    native_ufs_store_wr_ops __attribute__((weak_import)), native_ufs_store_wr_ticks __attribute__((weak_import)),
    native_ufs_store_sync_ops __attribute__((weak_import)), native_ufs_store_sync_ticks __attribute__((weak_import)),
    native_ufs_store_max_ticks __attribute__((weak_import));
extern volatile uint64_t native_ufs_read_ticks __attribute__((weak_import)), native_ufs_verify_ticks __attribute__((weak_import));
extern void native_ufs_window_text(char *, size_t) __attribute__((weak_import));
extern void boot_lsstore_watch(void) __attribute__((weak_import));
extern unsigned boot_lsstore_row(char *, unsigned) __attribute__((weak_import));
extern volatile uint32_t native_late_probe_step __attribute__((weak_import));
extern volatile uint32_t native_keyevents_stage __attribute__((weak_import));
extern volatile int native_keyevents_status __attribute__((weak_import));
extern volatile uint32_t native_cpufreq_stage __attribute__((weak_import));
extern struct vnode *rootvnode;
extern unsigned boot_ui_trace_hot_rows(char [][120], unsigned) __attribute__((weak_import));
extern unsigned long vm_kernel_slide;
extern volatile uint64_t native_gop_wait_stats[7] __attribute__((weak_import));
extern volatile uint32_t native_adreno_fence_wait[8] __attribute__((weak_import));
extern volatile uint32_t native_adreno_stall[24] __attribute__((weak_import));
extern volatile uint32_t native_adreno_stall_mem[59] __attribute__((weak_import));
extern volatile uint32_t native_adreno_stall_fault[32] __attribute__((weak_import));
extern volatile uint32_t native_adreno_unstick[15] __attribute__((weak_import));
extern volatile uint32_t native_adreno_fence_pending[8] __attribute__((weak_import));
extern volatile uint32_t native_adreno_job_time[8] __attribute__((weak_import));
extern volatile uint64_t native_adreno_long_jobs[8][8] __attribute__((weak_import));
extern volatile uint64_t native_adreno_slow_jobs[16][8] __attribute__((weak_import));
extern volatile uint64_t native_adreno_fence_wake[8] __attribute__((weak_import));
extern void boot_process_start(void) __attribute__((weak_import));
extern volatile uint32_t native_legacy_timeline[3][10] __attribute__((weak_import));
extern volatile uint32_t native_gpu_time[16] __attribute__((weak_import));
extern volatile uint32_t native_gpu_work[18] __attribute__((weak_import));
extern volatile uint32_t native_gpu_why[16] __attribute__((weak_import));
extern volatile uint32_t native_adreno_optime[15] __attribute__((weak_import));
extern volatile uint32_t native_adreno_tiletime[16] __attribute__((weak_import));
extern volatile uint32_t native_adreno_fragstats[16] __attribute__((weak_import));
extern volatile uint64_t native_adreno_maint[8] __attribute__((weak_import));
extern volatile uint32_t native_adreno_wait_asked[5] __attribute__((weak_import));
extern volatile uint32_t native_adreno_wptr_fence[4] __attribute__((weak_import));
extern volatile uint64_t native_adreno_wait_outer[4] __attribute__((weak_import));
extern volatile uint32_t native_adreno_export_stats[4] __attribute__((weak_import));
extern volatile int32_t native_touch_strokes[16][7] __attribute__((weak_import));
extern volatile uint32_t native_touch_stroke_count __attribute__((weak_import));
extern volatile uint32_t native_wifi_stats[29] __attribute__((weak_import));
extern volatile uint32_t native_wifi_dump[108] __attribute__((weak_import));
extern volatile uint32_t native_wifi_pmic[472] __attribute__((weak_import));
extern volatile uint32_t native_wifi_ep[16] __attribute__((weak_import));
extern volatile uint32_t native_wifi_pon[12] __attribute__((weak_import));
extern volatile uint32_t native_wifi_cfg[32] __attribute__((weak_import));
extern volatile uint32_t native_wifi_chip[16] __attribute__((weak_import));
extern volatile uint32_t native_wifi_ev[48] __attribute__((weak_import));
extern volatile uint32_t native_wifi_ldo[24] __attribute__((weak_import));
extern volatile uint32_t native_wifi_mhi[16] __attribute__((weak_import));
extern volatile uint32_t native_wifi_mhi_ms[8] __attribute__((weak_import));
// sheng's Wi-Fi text rings: nothing on this board writes them (their counts stay 0), and the build's weak defaults take these sizes
// into the kernel's __DATA, which has no room to spare (512 and 128 lines were 70 KiB). One line each keeps the symbols.
extern char native_wifi_text[1][112] __attribute__((weak_import));
extern volatile uint32_t native_wifi_text_n __attribute__((weak_import));
extern char native_wifi_note[1][112] __attribute__((weak_import));
extern volatile uint32_t native_wifi_note_n __attribute__((weak_import));
extern int native_ufs_extra_fault(uint32_t *) __attribute__((weak_import));
extern struct {uint32_t stage, scans, frames, beacons, bss_seen; int last_err;} nw_wifi_stats __attribute__((weak_import));
extern volatile uint64_t nw_wifi_where[4] __attribute__((weak_import));
extern volatile uint64_t nw_wifi_wait[3] __attribute__((weak_import));
extern volatile uint32_t native_dpu_stats[20] __attribute__((weak_import));
extern volatile uint32_t native_touch_jitter[3] __attribute__((weak_import));
extern volatile uint32_t native_touch_hold[14] __attribute__((weak_import));
extern char native_lookup_log[160][112] __attribute__((weak_import));
extern volatile unsigned native_lookup_count __attribute__((weak_import));
extern volatile uint32_t native_dpu_pipes[54] __attribute__((weak_import));
extern volatile uint32_t native_dpu_more[40] __attribute__((weak_import));
extern volatile uint32_t native_ufs_dpu_smmu[24] __attribute__((weak_import));
extern volatile uint32_t native_legacy_surfaces[14] __attribute__((weak_import));
extern volatile uint32_t native_legacy_direct[13] __attribute__((weak_import));
extern volatile uint32_t native_panel_scale_stats[11] __attribute__((weak_import));
extern volatile uint32_t native_scan_ubwc_setting __attribute__((weak_import)), native_scan_ubwc_stats[16] __attribute__((weak_import));
extern volatile uint32_t native_picture_time_us __attribute__((weak_import)), native_picture_time_stats[7] __attribute__((weak_import));
extern volatile uint32_t native_legacy_frames[9] __attribute__((weak_import));
extern volatile uint32_t native_legacy_probe[12] __attribute__((weak_import));
extern volatile uint32_t native_legacy_probe_ring[24][10] __attribute__((weak_import));
extern volatile uint32_t native_legacy_probe_next __attribute__((weak_import));
extern volatile uint32_t native_ufs_dpu_state __attribute__((weak_import));
extern volatile uint32_t native_ufs_dpu_check[8] __attribute__((weak_import));
extern volatile uint32_t native_ufs_dpu_dump[20] __attribute__((weak_import));
extern uint32_t native_ufs_dpu_live(unsigned reg) __attribute__((weak_import));
extern volatile int32_t native_adsp_stats[16] __attribute__((weak_import));
extern volatile int32_t native_audio_stats[16] __attribute__((weak_import));
extern volatile uint32_t native_audio_amps[6][4] __attribute__((weak_import));
extern volatile int32_t native_adsp_audio[8] __attribute__((weak_import));
extern volatile int32_t native_mic_stats[16] __attribute__((weak_import));
extern volatile int32_t native_audio_service[8] __attribute__((weak_import));
extern volatile uint64_t native_audio_clock[4] __attribute__((weak_import));
extern volatile int32_t native_audio_sync[5] __attribute__((weak_import));
extern volatile uint64_t native_audio_requests[17] __attribute__((weak_import));
extern volatile int32_t native_audio_passed __attribute__((weak_import));
extern volatile uint32_t native_mic_regs[16] __attribute__((weak_import));
extern volatile int32_t native_mic_capture[8] __attribute__((weak_import));
extern volatile int32_t native_mic_peaks[30] __attribute__((weak_import));
extern volatile uint32_t native_mic_capture_at __attribute__((weak_import)), native_mic_capture_s __attribute__((weak_import));
extern volatile uint32_t native_mic_extra[8] __attribute__((weak_import));
extern volatile uint32_t native_mic_port[8] __attribute__((weak_import));
extern volatile uint32_t native_mic_codec[4] __attribute__((weak_import));
extern volatile uint32_t native_mic_page[4] __attribute__((weak_import));
#include "ShengAudioAbi.h"
// Diagnostics, off the hot paths: size over speed (the iOS 27 kernel's code has no room left; 2026-12-19 upstream sync).
#pragma clang attribute push (__attribute__((minsize)), apply_to = function)
extern const ShengAudioDiag *sheng_audio_diag(void) __attribute__((weak_import));
extern volatile uint64_t native_audio_pa __attribute__((weak_import));
extern char native_adsp_text[96] __attribute__((weak_import));
extern volatile int32_t native_battery_stats[16] __attribute__((weak_import));
extern volatile int32_t native_qrtr_stats[16] __attribute__((weak_import));
extern volatile int32_t native_battery_raw[10] __attribute__((weak_import));
extern volatile int32_t native_charger_stats[16] __attribute__((weak_import));
extern char native_qrtr_text[96] __attribute__((weak_import));
extern volatile int32_t native_wpss_stats[16] __attribute__((weak_import));
extern int asteroids_camera_row(unsigned index, char *out, size_t cap) __attribute__((weak_import));
extern int asteroids_camera_line(char *out, size_t cap) __attribute__((weak_import));
extern int asteroids_icp_row(unsigned index, char *out, size_t cap) __attribute__((weak_import));
extern volatile int32_t native_video_stats[24] __attribute__((weak_import));
extern char native_video_text[128] __attribute__((weak_import));
extern volatile uint32_t vt_paravirt_stage __attribute__((weak_import)), vt_paravirt_opens, vt_paravirt_messages, vt_paravirt_refused, vt_host_sessions,
    vt_host_frames_in, vt_host_frames_out, vt_host_frames_dropped, vt_host_errors, vt_host_error_stage, vt_host_unknown, vt_host_last_unknown,
    vt_host_trace_count, iris_media_stats[14];
extern volatile int32_t vt_host_error_value;
extern char vt_host_trace[8][112];
extern char native_wpss_text[96] __attribute__((weak_import));
extern char native_wpss_services[160] __attribute__((weak_import));
extern char native_wpss_files[256] __attribute__((weak_import));
extern volatile uint32_t native_wpss_wlen[4] __attribute__((weak_import));
extern char native_wpss_crash[224] __attribute__((weak_import));
// asteroids: Bluetooth (BluetoothProbe.cpp, BluetoothFirmware.c, drivers/QcaBluetooth), sheng's rows.
extern volatile uint64_t native_bluetooth_stats[32] __attribute__((weak_import));
extern uint8_t native_bluetooth_boot_rx[512] __attribute__((weak_import));
extern volatile uint32_t native_bluetooth_boot_rx_length __attribute__((weak_import));
extern uint8_t native_bluetooth_boot_tail[256] __attribute__((weak_import));
extern volatile uint32_t native_bluetooth_boot_tail_length __attribute__((weak_import));
extern volatile uint32_t native_bluetooth_boot_state[12] __attribute__((weak_import));
extern volatile uint32_t native_bluetooth_processes[4] __attribute__((weak_import));
extern volatile uint64_t native_bluetooth_ibs[8] __attribute__((weak_import));
extern char *volatile native_bluetooth_boot_text __attribute__((weak_import));
extern volatile uint32_t native_bluetooth_boot_text_length __attribute__((weak_import));
extern volatile uint32_t qbt_transport_activity[4] __attribute__((weak_import));
extern volatile uint32_t native_bluetooth_firmware_source __attribute__((weak_import));
extern char native_bluetooth_files[256] __attribute__((weak_import));
extern volatile int32_t native_wlan_stats[16] __attribute__((weak_import));
extern char native_wlan_bss[224] __attribute__((weak_import));
extern char *native_wlan_lines __attribute__((weak_import));
extern volatile uint32_t native_wlan_lines_n __attribute__((weak_import));
extern volatile uint32_t native_swipe_stats[16] __attribute__((weak_import));
extern volatile int32_t native_touch_extent[4] __attribute__((weak_import));
extern volatile uint32_t native_adreno_method_stats[20][4] __attribute__((weak_import));
extern volatile uint64_t native_adreno_vm_phase_us[2][8] __attribute__((weak_import));
extern volatile uint64_t native_adreno_vm_kind_us[5][3] __attribute__((weak_import));
extern volatile uint64_t native_adreno_obs3_stats[2][26] __attribute__((weak_import));
extern volatile uint32_t native_adreno_map_fail[7][2] __attribute__((weak_import));
// T64: user BOs from system memory (sheng's Adreno740 882f4bf): [0] made, [1] their spans, [2] refused, [3] last refusal, [4] MiB now,
// [5] peak MiB, [6] kernel-owned allocations, [7] import spans.
extern volatile uint32_t native_adreno_bo_memory[8] __attribute__((weak_import));
// T65: the BO pool again (sheng's ad01b92 chunks, reserved at bring-up from XNU's memory): [0] MiB, [1] BOs from it, [2] sent to the
// system (no room), [3] MiB in use, [4] peak MiB, [5] the reservation's last IOReturn, [6] the write-combine's (bit 31 tried), [7] chunks.
extern volatile uint32_t native_adreno_pool_stats[8] __attribute__((weak_import));
// T64: GpuPowerProbe's kernel-client test (mode 17): the stage (0x108 passed, 0x10e missed), its counters and its result lines. A missed
// test leaves the accelerator unpublished, so every process renders on the CPU (T64's first boot).
extern volatile uint32_t native_gpu_power_stage __attribute__((weak_import));
extern uint32_t native_gpu_uc[16] __attribute__((weak_import));
extern char native_gpu_uc_text[4][120] __attribute__((weak_import));
extern volatile uint32_t native_adreno_wc_audit[6] __attribute__((weak_import));
extern volatile uint32_t native_adreno_wc_seen[11] __attribute__((weak_import));
extern volatile uint32_t native_adreno_audit_control[2] __attribute__((weak_import));
extern volatile uint32_t native_adreno_wc_distrusted __attribute__((weak_import));
extern volatile uint32_t native_adreno_submit_ibs[4] __attribute__((weak_import));
extern volatile uint32_t native_touch_edge_stats[4] __attribute__((weak_import));
extern volatile uint32_t native_touch_hid_multi[3] __attribute__((weak_import));
extern volatile int32_t native_backlight_request[6] __attribute__((weak_import));
extern volatile uint64_t native_adreno_reassert_ticks __attribute__((weak_import));
extern volatile uint64_t native_adreno_cache_stats[5] __attribute__((weak_import));
// NativeAdrenoPublish.cpp: per process name that opened the GPU, and the processes that asked the Metal discovery for its plugin.
struct native_adreno_client_record {char name[20]; uint32_t opens, refused, closes, slot, peak_mib, last_refusal;};
extern struct native_adreno_client_record native_adreno_client_log[8] __attribute__((weak_import));
struct native_adreno_client_text {char name[20]; char text[64];};
extern struct native_adreno_client_text native_adreno_client_text[8] __attribute__((weak_import));
// T62 (sheng's iPadOS 27 driver): per-process GPU address spaces and hang recovery (NativeAdrenoPublish.cpp, NativeAdrenoSmmuMemory.cpp).
extern volatile uint32_t native_adreno_table_switches[8] __attribute__((weak_import));
extern bool native_adreno_preempt_stats(uint32_t *out) __attribute__((weak_import));
extern volatile uint32_t native_gpu_preempt[8] __attribute__((weak_import));
extern volatile uint32_t native_adreno_switch_count __attribute__((weak_import));
extern volatile uint32_t native_adreno_switch_log[16][34] __attribute__((weak_import));
extern volatile uint32_t native_adreno_switch_timeout[2][30] __attribute__((weak_import)), native_adreno_switch_timeouts __attribute__((weak_import));
extern volatile uint32_t native_adreno_prio_log[32][6] __attribute__((weak_import));
extern volatile uint32_t native_adreno_prio_count __attribute__((weak_import));
extern volatile uint32_t native_adreno_cp_aperture[4] __attribute__((weak_import));
extern volatile uint32_t native_adreno_table_pages[4] __attribute__((weak_import));
extern volatile uint32_t native_adreno_recovery[8] __attribute__((weak_import));
extern volatile uint32_t native_adreno_recovery_fault[5] __attribute__((weak_import));
extern volatile uint32_t native_adreno_hang_power[4][12] __attribute__((weak_import));
extern unsigned cpu_top_rows(char rows[][160], unsigned max) __attribute__((weak_import));   // CpuTopProbe.cpp
extern volatile uint32_t *native_adreno_perf __attribute__((weak_import));   // [0..31] PASS totals, [32] long-job captures, [33..] the capture
extern unsigned NativeAdrenoGpuContextInputBits(void) __attribute__((weak_import));
extern volatile uint32_t native_adreno_mount_fail[4] __attribute__((weak_import));
extern volatile uint32_t native_adreno_window_overflow[4][3] __attribute__((weak_import));
extern volatile uint32_t native_adreno_client_stats[5][6] __attribute__((weak_import));
struct native_adreno_asker_record {char name[20]; uint32_t reads;};
extern struct native_adreno_asker_record native_adreno_metal_askers[12] __attribute__((weak_import));
extern char native_gpu_coherence_row[120] __attribute__((weak_import));
extern size_t boot_progress_profile_rows(char *, size_t) __attribute__((weak_import));
extern size_t boot_progress_spawn_rows(char *, size_t) __attribute__((weak_import));
extern volatile uint64_t native_gpu_idle_sleeps __attribute__((weak_import));
extern volatile uint64_t native_gpu_idle_timeouts __attribute__((weak_import));
extern volatile uint64_t native_gpu_idle_spins __attribute__((weak_import));
extern volatile uint32_t native_adreno_coherent_skips[4] __attribute__((weak_import));
extern volatile uint32_t native_adreno_io_coherent __attribute__((weak_import));
extern char native_cpufreq_row[120] __attribute__((weak_import));
extern char (*native_perf_rows)[200] __attribute__((weak_import));   // MemVotes.h
// XNU's memory counters for [mem use] (osfmk/vm/vm_resident.c, vm_compressor.c; bsd/kern/kern_memorystatus.c). The kill counts are
// [JETSAM_PRIORITY_MAX + 1][JETSAM_REASON_MEMORYSTATUS_MAX - 1]: cause - 1 below idle-exit (9), cause - 2 above it.
extern unsigned int vm_page_free_count, vm_page_wire_count, vm_page_anonymous_count;
extern uint32_t c_segment_count, c_swappedout_count, c_swappedout_sparse_count, vm_compressor_pool_size(void);
extern uint32_t c_segment_pages_compressed;
extern uint32_t memorystatus_kill_counts[211][16];
extern uint32_t native_gpu_dcvs_mhz(unsigned slot) __attribute__((weak_import));   // GpuPowerProbe.cpp
extern uint32_t native_gpu_perf_vote[2] __attribute__((weak_import));
extern volatile uint32_t native_gpu_dcvs[15] __attribute__((weak_import));
extern volatile uint32_t native_gpu_windows[8] __attribute__((weak_import));
extern volatile int32_t *native_gpu_thermal __attribute__((weak_import));   // GpuPowerProbe.cpp T45, heap
// UniXNU ArmCpu: interrupts taken (counts always kept; [irq] rows)
extern uint64_t armcpu_spi_count(uint32_t intid) __attribute__((weak_import));
extern volatile uint32_t armcpu_core_timer[8] __attribute__((weak_import)), armcpu_core_sgi[8] __attribute__((weak_import));
extern volatile uint32_t native_cpufreq_gov[9] __attribute__((weak_import));
extern volatile uint32_t native_cpufreq_boosts __attribute__((weak_import));
extern volatile uint32_t native_cpufreq_frame[2] __attribute__((weak_import));
extern volatile uint32_t native_cpufreq_throttle[9] __attribute__((weak_import));
extern volatile uint64_t native_adreno_fence_phys __attribute__((weak_import));
extern int (*native_adreno_dram_read32)(uint64_t, uint32_t *) __attribute__((weak_import));
extern int (*native_adreno_cached_read32)(uint64_t, uint32_t *) __attribute__((weak_import));
extern volatile uint32_t native_adreno_ring_log[4][4 + 112] __attribute__((weak_import));
extern volatile uint32_t native_adreno_ring_log_count __attribute__((weak_import));
extern volatile uint32_t native_adreno_ib_log[4][4 + 28] __attribute__((weak_import));
extern volatile uint32_t native_adreno_ib_log_count __attribute__((weak_import));
extern unsigned native_legacy_properties_now(char *, unsigned) __attribute__((weak_import));
extern unsigned native_legacy_clients_dump(char *, unsigned) __attribute__((weak_import));
extern unsigned native_legacy_swap_timeline(char *, unsigned) __attribute__((weak_import));
extern unsigned native_legacy_prepare_report(char *, unsigned) __attribute__((weak_import));
extern char native_adreno_metal_rows[48][96] __attribute__((weak_import));
extern unsigned native_legacy_state_words(char *, unsigned) __attribute__((weak_import));
extern volatile uint32_t native_adreno_view_diag[6] __attribute__((weak_import));
extern int boot_reset_probe(char *, unsigned) __attribute__((weak_import));
extern int boot_reset_bootloader(char *, unsigned) __attribute__((weak_import));
extern int boot_reset_mark_bootloader(char *, unsigned) __attribute__((weak_import));
extern int boot_reset_watchdog(uint32_t, char *, unsigned) __attribute__((weak_import));
extern volatile uint64_t native_adreno_import_diag[10] __attribute__((weak_import));
extern volatile uint32_t native_adreno_import_stage __attribute__((weak_import));
extern volatile uint64_t native_adreno_import_live[3 + 8 * 4] __attribute__((weak_import));
extern volatile uint32_t native_adreno_import_persistent[2] __attribute__((weak_import));
extern volatile uint64_t native_adreno_import_fail_pa __attribute__((weak_import)), native_adreno_import_fail_offset __attribute__((weak_import));
// What the reset probe and the autoreset attempt saw, for the [reset] section of the log.
static char boot_log_reset_probe_text[240], boot_log_reset_result[120], boot_log_reset_mark[64], boot_log_reset_watchdog[120];
// The kernel message buffer (bsd/sys/msgbuf.h); only these leading fields are read.
struct boot_log_msgbuf {int msg_magic, msg_size, msg_bufx, msg_bufr; char *msg_bufc;};
extern struct boot_log_msgbuf *msgbufp;

enum {LogBlock = 4096, LogMsgFirst = 1, LogMsgBlocks = 32, LogSlotFirst = 33, LogSlotBlocks = 16, LogPeriodMs = 2000, LogMaxErrors = 3,
      LogExportStage = 64};   // export bytes staged per write: 256 KiB
struct boot_log_header {
  char magic[8];                 // "SHLOG001"
  uint32_t version, header_bytes;
  uint64_t boot_id;              // CNTPCT when the writer started: tells one run from the next
  uint64_t first_lba;            // absolute 4096-byte LBA of block 0 on LUN 0
  uint32_t window_blocks, msg_first, msg_blocks, msg_bytes, slot_first, slot_blocks, slot_count, slots_written;
  uint32_t uptime_s, rounds, write_errors, gpt_open, gpt_last, state;
  char tag[32];
  // version 3: the newest complete export at block export_first of the export region (export_blocks long, ending export_below blocks
  // below block 0 of this window); export_bytes 0 = nothing exported yet
  uint32_t export_first, export_blocks, export_bytes, export_generation;
  uint32_t export_below;
  // version 4: the diagnostic file export (BootDiagExport.c) at block diag_first of the export region, diag_bytes long (0 = none)
  uint32_t diag_first, diag_bytes;
};
// Writer state for the board page: 0 off, 1 waiting for the window, 2 writing, 3 stopped after errors, 4 stopped (GPT changed).
volatile uint32_t boot_log_state, boot_log_rounds, boot_log_errors;
volatile uint64_t boot_log_first_lba;
// Why the log window was refused (the source storage runtime reports it, sheng's BootLog.c); null while it opens.
const char *volatile boot_log_open_refusal;
static int boot_log_started;
static uint8_t *boot_log_buffer;   // LogMsgBlocks blocks: the message buffer, then reused for a slot and the header

// The export: boot_log_export_put takes the blob's pieces in order (any thread) and writes them through a staging buffer straight into
// the half of the export region that does not hold the last complete blob; once the last piece is on the medium that blob becomes the
// complete one, and the writer's next header names it. The lock serialises pieces and guards the counters.
static IOLock *export_lock;
static uint8_t *export_stage;
static uint32_t export_region;   // blocks of the export region, 0 = none
static uint32_t export_total, export_filled, export_generation, export_target, export_ready, export_ready_bytes, export_ready_first;
// The diagnostic file export takes the half the ready blob does not hold; from then on the plugin's exports are refused (-7), so neither
// overwrites the other. diag_status: 0 not asked, 1 running, 2 done, negative failed.
// The GPU trace export (sheng-gpu-trace-export) runs again and again: each round goes into the quarter of that half the header does
// not name, so the header always names a complete one. The full export, once asked, takes the whole half and ends the rounds.
static uint32_t diag_first, diag_bytes, diag_rounds;
static int diag_owned;
volatile int boot_diag_status;
extern volatile uint32_t boot_diag_files __attribute__((weak_import));
extern volatile uint32_t boot_diag_skipped __attribute__((weak_import));
extern volatile uint32_t boot_diag_errors __attribute__((weak_import));
extern uint64_t boot_diag_scan(uint64_t) __attribute__((weak_import));
extern uint64_t boot_diag_scan_gpu(uint64_t) __attribute__((weak_import));
extern int boot_diag_stream(int (*)(const void *, uint32_t, void *), void *) __attribute__((weak_import));
int boot_log_export_put(uint32_t generation, uint32_t total, uint32_t offset, const void *data, uint32_t size) {
  if (!export_lock || !generation || !total || !data || !size || offset > total || size > total - offset) return -1;
  IOLockLock(export_lock);
  int status = 0;
  const uint32_t half = export_region / 2, stage = LogExportStage * LogBlock;
  if (!half || !&native_ufs_export_write) status = -4;
  else if (total > (uint64_t)half * LogBlock) status = -5;
  else if (diag_owned) status = -7;
  else if (export_ready & 0x80000000u) status = -10;   // a generation with the top bit set (a device's RAM dump) is kept
  if (!status && !export_stage) export_stage = (uint8_t *)IOMallocAligned(stage, LogBlock);
  if (!status && !export_stage) status = -2;
  if (!status && offset == 0) {
    export_generation = generation; export_total = total; export_filled = 0;
    export_target = export_ready && export_ready_first == 0 ? half : 0;
  }
  if (!status && (generation != export_generation || total != export_total || offset != export_filled)) status = -3;   // only in order
  const uint8_t *from = (const uint8_t *)data;
  while (!status && size) {
    const uint32_t at = export_filled % stage, n = size < stage - at ? size : stage - at;
    memcpy(export_stage + at, from, n);
    export_filled += n; from += n; size -= n;
    const int full = at + n == stage, done = export_filled == export_total;
    if (full || done) {
      const uint32_t used = at + n, blocks = (used + LogBlock - 1) / LogBlock;
      if (used % LogBlock) memset(export_stage + used, 0, blocks * LogBlock - used);
      if (!native_ufs_export_write(export_target + (export_filled - used) / LogBlock, blocks, export_stage)) {
        status = -6; export_generation = 0;   // the next generation starts over
      }
    }
    if (!status && done) {export_ready = export_generation; export_ready_bytes = export_total; export_ready_first = export_target;}
  }
  IOLockUnlock(export_lock);
  return status;
}

// The diagnostic export's writer: the same staging as boot_log_export_put, into its own half.
struct diag_sink {uint8_t *stage; uint32_t target, filled;};
static int diag_flush(struct diag_sink *k) {
  const uint32_t stage = LogExportStage * LogBlock, used = k->filled % stage ? k->filled % stage : stage;
  const uint32_t blocks = (used + LogBlock - 1) / LogBlock;
  if (used % LogBlock) memset(k->stage + used, 0, blocks * LogBlock - used);
  return native_ufs_export_write(k->target + (k->filled - used) / LogBlock, blocks, k->stage) ? 0 : -6;
}
static int diag_emit(const void *data, uint32_t size, void *arg) {
  struct diag_sink *k = arg;
  const uint32_t stage = LogExportStage * LogBlock;
  const uint8_t *from = data;
  while (size) {
    const uint32_t at = k->filled % stage, n = size < stage - at ? size : stage - at;
    memcpy(k->stage + at, from, n);
    k->filled += n; from += n; size -= n;
    if (at + n == stage && diag_flush(k)) return -6;
  }
  return 0;
}
static void diag_thread(void *arg, wait_result_t wait) {
  (void)wait;
  const int gpu = arg != NULL;   // a GPU trace round
  IOLockLock(export_lock);
  const uint32_t half = export_region / 2, base = export_ready && export_ready_first == 0 ? half : 0, quarter = half / 2;
  uint32_t room = half;
  struct diag_sink k = {NULL, base, 0};
  if (gpu) {k.target = diag_bytes && diag_first == base ? base + quarter : base; room = quarter;}
  else diag_bytes = 0;   // the full export overwrites the quarter the header may name
  diag_owned = half != 0;
  IOLockUnlock(export_lock);
  int status = -4;
  if (half && &native_ufs_export_write && (k.stage = (uint8_t *)IOMallocAligned(LogExportStage * LogBlock, LogBlock))) {
    const uint64_t budget = (uint64_t)room * LogBlock - 16;
    const uint64_t stream = gpu ? boot_diag_scan_gpu(budget) : boot_diag_scan(budget);
    const uint32_t head[4] = {0, 0, (uint32_t)stream, 0};
    if (!stream) status = -8;
    else {
      status = diag_emit("SHEXR001", 8, &k);
      if (!status) status = diag_emit(&head[2], 8, &k);
      if (!status) status = boot_diag_stream(diag_emit, &k);
      if (!status && k.filled % (LogExportStage * LogBlock)) status = diag_flush(&k);
      if (!status && k.filled != stream + 16) status = -9;
    }
    IOFreeAligned(k.stage, LogExportStage * LogBlock);
  }
  IOLockLock(export_lock);
  if (!status) {diag_first = k.target; diag_bytes = k.filled; ++diag_rounds;}
  IOLockUnlock(export_lock);
  boot_diag_status = status ? status : 2;
}

static uint64_t log_ticks(void) {uint64_t v; __asm__ volatile("isb\n\tmrs %0, cntpct_el0" : "=r"(v)); return v;}

// Appends a text row without its trailing blanks; returns the new length (never past cap - 1).
static size_t put(char *out, size_t at, size_t cap, const char *text, size_t max) {
  size_t n = strnlen(text, max);
  while (n && (text[n - 1] == ' ' || text[n - 1] == 0)) --n;
  for (size_t i = 0; i < n && at + 2 < cap; ++i) {char c = text[i]; out[at++] = (c >= 32 && c < 127) ? c : '?';}
  if (at + 1 < cap) out[at++] = '\n';
  return at;
}

// The [UI SIZE] row, also read live as kern.ui_size (BenchProbe.c); returns its length, 0 without ui-points.
int boot_log_ui_size(char *row, size_t size);
int boot_log_ui_size(char *row, size_t size) {
  static const char *const why[7] = {"", "not a size", "no direct scanout", "no mapping", "pipe not as at boot", "no scaler", "DISPLAY CLOCK TOO LOW"};
  if (!&native_panel_scale_stats || !native_panel_scale_stats[0]) return 0;
  const volatile uint32_t *s = native_panel_scale_stats;
  const uint32_t bad = (s[0] >> 16) == 0xdead ? s[0] & 7 : 0;
  char clock[24] = "NOT READABLE";
  if (s[4] != 0xffffffff) snprintf(clock, sizeof clock, "%u", s[4]);
  return scnprintf(row, size, "[UI SIZE] %s%s | %ux%u on %ux%u | clock %s kHz needs %u | UNDERRUNS %u | frames %u by CPU %x switches %u | scaler %x differ %x",
                   bad ? "REFUSED: " : s[0] == 2 ? "on" : "chosen, no frame yet", bad < 7 ? why[bad] : "", s[1] & 0xffff, s[1] >> 16, s[2] & 0xffff, s[2] >> 16,
                   clock, s[5], s[8], s[6], s[10], s[7], s[3], s[9]);
}

static size_t compose(char *out, size_t cap, uint32_t slot, unsigned now) {
  size_t at = 0;
  char head[96];
  snprintf(head, sizeof head, "#slot %u t=%us tag=%s", slot, now, &boot_progress_tag ? boot_progress_tag() : "");
  at = put(out, at, cap, head, sizeof head);
  if (&boot_progress_page_text) {
    at = put(out, at, cap, "[page]", 8);
    for (unsigned i = 0; i < 48; ++i) if (boot_progress_page_text[i][0]) at = put(out, at, cap, boot_progress_page_text[i], 120);
  }
  if (&boot_progress_banner_text && &boot_progress_banner_rows) {
    unsigned rows = boot_progress_banner_rows; if (rows > 49) rows = 49;
    at = put(out, at, cap, "[banner]", 10);
    for (unsigned i = 0; i < rows; ++i) at = put(out, at, cap, boot_progress_banner_text[i], 120);
  }
  if (&boot_progress_ext) {
    at = put(out, at, cap, "[ext]", 8);
    for (unsigned i = 0; i < 8; ++i) {char row[56]; snprintf(row, sizeof row, "X%u %.47s", i, boot_progress_ext[i]); at = put(out, at, cap, row, sizeof row);}
  }
  // The Data store's counters (NativeRamBlock), a row of their own: the ext slots they once shared are taken by other kits.
  if (&native_data_persist_state && native_data_persist_state) {
    char row[400];
    snprintf(row, sizeof row, "D st=%u hdr=%u gpt=%x/%x lba=%llx pres=%llu ld=%llu wr=%llu cm=%llu er=%llu pages=%llu", native_data_persist_state,
             native_data_persist_header, native_data_persist_gpt, native_data_persist_gpt_after, (unsigned long long)native_data_persist_first_lba,
             (unsigned long long)native_data_persist_present, (unsigned long long)native_data_persist_loaded, (unsigned long long)native_data_persist_writes,
             (unsigned long long)native_data_persist_syncs, (unsigned long long)native_data_persist_errors, (unsigned long long)native_data_persist_pages);
    at = put(out, at, cap, "[data]", 8);
    at = put(out, at, cap, row, sizeof row);
  }
  // The payload's GPU addon (kern_exec.c native_gpu_addon_install): files in it (-1 none), written, already equal, failed, last error; then
  // the stage/status of the boot-time addon mounts (stage 5 = mounted and both entries visible): plugin, launchd job, wallpaper, audio
  // server plug-in.
  if (&native_gpu_addon_files && &native_gpu_addon_stage) {
    char row[140];
    snprintf(row, sizeof row, "A files=%d wr=%d same=%d fail=%d err=%d mount=%d/%d mount2=%d/%d mount3=%d/%d mount4=%d/%d", native_gpu_addon_files,
             native_gpu_addon_written, native_gpu_addon_same, native_gpu_addon_failed, native_gpu_addon_error, native_gpu_addon_stage,
             native_gpu_addon_status, native_gpu_addon2_stage, native_gpu_addon2_status, &native_gpu_addon3_stage ? native_gpu_addon3_stage : 0,
             &native_gpu_addon3_status ? native_gpu_addon3_status : 0, &native_gpu_addon4_stage ? native_gpu_addon4_stage : 0,
             &native_gpu_addon4_status ? native_gpu_addon4_status : 0);
    at = put(out, at, cap, row, sizeof row);
  }
  // The OS cryptex path (kern_exec.c native_cryptex_os_view; stage 5 = a WebKit extension found through /System/Cryptexes/OS) and the
  // removed MobileGestalt cache (0 removed, 2 none there).
  if (&native_cryptex_os_stage && &native_gestalt_cache_status) {
    char row[80];
    snprintf(row, sizeof row, "[cryptex os] stage=%d status=%d gestalt-cache=%d ls-store=%d", native_cryptex_os_stage, native_cryptex_os_status,
             native_gestalt_cache_status, &native_ls_store_status ? native_ls_store_status : -9);
    at = put(out, at, cap, row, sizeof row);
  }
  // The one-time copy of the OS volume's staged system apps into Data (kern_exec.c native_staged_apps_prepare): stage (2 copied, 3 copied
  // before, -1 no source), directories, files, MiB, failures and the last error.
  if (&native_staged_apps_stage) {
    char row[120];
    snprintf(row, sizeof row, "S st=%d dirs=%d files=%d mib=%d fail=%d err=%d", native_staged_apps_stage, native_staged_apps_dirs,
             native_staged_apps_files, native_staged_apps_mib, native_staged_apps_failed, native_staged_apps_error);
    at = put(out, at, cap, row, sizeof row);
    if (native_staged_apps_stage == 1 && &native_staged_apps_path) {
      snprintf(row, sizeof row, "S at %.100s", native_staged_apps_path);
      at = put(out, at, cap, row, sizeof row);
    }
  }
  // Power and volume buttons (ButtonProbe.cpp): stage (3 armed, negative the failed step), interrupts, reports, pressed mask, the power and
  // GPIO APIDs, interrupts of other APIDs cleared, PDC version, last error, spurious interrupts.
  if (&native_buttons_stats) {
    char row[120];
    snprintf(row, sizeof row, "B st=%d irq=%d rep=%d mask=%x apid=%d/%d off=%d pdc=%x err=%d spur=%d", native_buttons_stats[0], native_buttons_stats[1],
             native_buttons_stats[2], native_buttons_stats[3], native_buttons_stats[4], native_buttons_stats[5], native_buttons_stats[6],
             native_buttons_stats[7], native_buttons_stats[8], native_buttons_stats[9]);
    at = put(out, at, cap, row, sizeof row);
    // Presses reported to iOS: power, volume up, volume down, and when the last one was (ms since boot).
    if (&native_buttons_presses) {
      snprintf(row, sizeof row, "[buttons] power=%u up=%u down=%u last=%u", native_buttons_presses[0], native_buttons_presses[1],
               native_buttons_presses[2], native_buttons_presses[3]);
      at = put(out, at, cap, row, sizeof row);
    }
  }
  // The wall clock, UTC: ArmDTPlatform's RTC forwarding (1 an RTC declared, 2 found, 3 found read-only; reads, offset restores, offset
  // stores, the last store's result), QcomPmicRtc (stage, APID, counter, failed reads) and the kernel's offset file on Data (restore result,
  // -1 not run, 2 none saved; stores; the last store's errno). A year of 1970 means no time was ever set or restored.
  if (&armdt_platform_rtc_stats) {
    char row[120];
    clock_sec_t secs = 0; clock_usec_t usecs = 0; clock_get_calendar_microtime(&secs, &usecs);
    long z = (long)(secs / 86400) + 719468, era = z / 146097; unsigned doe = (unsigned)(z - era * 146097);
    unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365, doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    unsigned mp = (5 * doy + 2) / 153, day = doy - (153 * mp + 2) / 5 + 1, mon = mp < 10 ? mp + 3 : mp - 9;
    unsigned year = (unsigned)(yoe + era * 400 + (mon <= 2)), sod = (unsigned)(secs % 86400);
    snprintf(row, sizeof row, "RTC %04u-%02u-%02u %02u:%02u:%02u plat %d r%d rst%d st%d/%d pmic %d a%d c%u f%d file %d st%d e%d", year, mon, day,
             sod / 3600, sod / 60 % 60, sod % 60, armdt_platform_rtc_stats[0], armdt_platform_rtc_stats[1], armdt_platform_rtc_stats[2],
             armdt_platform_rtc_stats[3], armdt_platform_rtc_stats[4], &qcom_pmic_rtc_stats ? qcom_pmic_rtc_stats[0] : 0,
             &qcom_pmic_rtc_stats ? qcom_pmic_rtc_stats[2] : 0, &qcom_pmic_rtc_stats ? (unsigned)qcom_pmic_rtc_stats[3] : 0,
             &qcom_pmic_rtc_stats ? qcom_pmic_rtc_stats[5] : 0, &native_rtc_offset_status ? native_rtc_offset_status[0] : -9,
             &native_rtc_offset_status ? native_rtc_offset_status[1] : 0, &native_rtc_offset_status ? native_rtc_offset_status[2] : 0);
    at = put(out, at, cap, row, sizeof row);
  }
  // Panel brightness (AppleARMBacklight.cpp): stage (3 published, negative the failed step), requests, last level, the levels read back from
  // both drivers at start, transfer errors, last failed M_IRQ status, both engines' protocol and clock configuration, last error.
  if (&native_backlight_stats) {
    char row[150];
    snprintf(row, sizeof row, "L st=%d req=%d lvl=%d a=%d b=%d xerr=%d irq=%x ea=%x eb=%x err=%d goal=%d fade=%d", native_backlight_stats[0],
             native_backlight_stats[1], native_backlight_stats[2], native_backlight_stats[3], native_backlight_stats[4], native_backlight_stats[5],
             native_backlight_stats[6], native_backlight_stats[7], native_backlight_stats[8], native_backlight_stats[9],
             &native_backlight_request ? native_backlight_request[0] : -1, &native_backlight_request ? native_backlight_request[1] : -1);
    at = put(out, at, cap, row, sizeof row);
    // The request path and the engines: request timer runs, fades begun, interrupts from a and b, interrupt mode, timeouts, transfers.
    snprintf(row, sizeof row, "L path runs=%d fades=%d irq=%d/%d mode=%d tmo=%d done=%d empty=%d last=%x", &native_backlight_request ? native_backlight_request[2] : -1,
             &native_backlight_request ? native_backlight_request[3] : -1, native_backlight_stats[10], native_backlight_stats[11],
             native_backlight_stats[12], native_backlight_stats[13], native_backlight_stats[15],
             &native_backlight_request ? native_backlight_request[4] : -1, &native_backlight_request ? (unsigned)native_backlight_request[5] : 0u);
    at = put(out, at, cap, row, sizeof row);
    // How transfers complete: interrupts from each engine, interrupt mode (1 attached, 0 polling, else the attach result), timeouts,
    // attach tries and transfers done.
    snprintf(row, sizeof row, "L2 ia=%d ib=%d mode=%d to=%d tries=%d done=%d", native_backlight_stats[10], native_backlight_stats[11],
             native_backlight_stats[12], native_backlight_stats[13], native_backlight_stats[14], native_backlight_stats[15]);
    at = put(out, at, cap, row, sizeof row);
  }
  if (&boot_progress_ext_wide)
    for (unsigned i = 0; i < 2; ++i) {char row[120]; snprintf(row, sizeof row, "W%u %.111s", i, boot_progress_ext_wide[i]); at = put(out, at, cap, row, sizeof row);}
  // Every traced process's stacks (the banner shows only what fits the panel): role 0..3 are the boot-ui-focus slots, main thread in full
  // (symbolicate with unslid = address - cache slide), then its thread groups.
  if (&boot_ui_trace_role_rows) {
    static char rows[64][120];
    at = put(out, at, cap, "[stacks]", 10);
    for (unsigned role = 0; role < 4; ++role) {
      unsigned n = boot_ui_trace_role_rows(role, rows, 64, 2);   // 2: with each thread group's deeper frames
      for (unsigned i = 0; i < n; ++i) at = put(out, at, cap, rows[i], 120);
    }
  }
  // asteroids T73: until the root is mounted, where bsd_autoconf's late probes are (native_late_probe_step, LegacyDisplayProbe.cpp; key
  // events and CPU clock stages) and every kernel thread that waits with its stack (BootUiTraceProbe.c), for the hangs before the root mount.
  if (!rootvnode) {
    char row[120];
    snprintf(row, sizeof row, "[late probe] step %u keyevents %u/%d cpufreq %u", &native_late_probe_step ? native_late_probe_step : 0,
             &native_keyevents_stage ? native_keyevents_stage : 0, &native_keyevents_status ? native_keyevents_status : 0,
             &native_cpufreq_stage ? native_cpufreq_stage : 0);
    at = put(out, at, cap, row, sizeof row);
    if (&boot_kthread_blocked_rows) {
      static char rows[150][120];
      unsigned n = boot_kthread_blocked_rows(rows, 150);
      at = put(out, at, cap, n ? "[kernel threads]" : "[kernel threads] task lock busy", 40);
      for (unsigned i = 0; i < n; ++i) at = put(out, at, cap, rows[i], 120);
    }
  }
  if (&native_legacy_state_words) {
    static char words[240];
    if (native_legacy_state_words(words, sizeof words)) {at = put(out, at, cap, "[display state]", 16); at = put(out, at, cap, words, sizeof words);}
  }
  if (&native_legacy_prepare_report) {
    char row[220];
    native_legacy_prepare_report(row, sizeof row);
    at = put(out, at, cap, "[scanout prepare]", 18); at = put(out, at, cap, row, sizeof row);
  }
  if (&native_legacy_swap_timeline) {
    static char timeline[4096];
    if (native_legacy_swap_timeline(timeline, sizeof timeline)) {
      at = put(out, at, cap, "[swap timeline]", 16);
      for (char *line = timeline; *line && at + 130 < cap;) {
        char *end = strchr(line, '\n');
        if (end) *end = 0;
        at = put(out, at, cap, line, 120);
        if (!end) break;
        line = end + 1;
      }
    }
  }
  if (&native_adreno_metal_rows && native_adreno_metal_rows[0][0]) {
    at = put(out, at, cap, "[metal table]", 14);
    for (unsigned r = 0; r < 48 && at + 130 < cap; ++r)
      if (native_adreno_metal_rows[r][0]) at = put(out, at, cap, (const char *)native_adreno_metal_rows[r], 96);
  }
  // The framebuffer user clients' notification slots (is the render server's vsync registered?).
  if (&native_legacy_clients_dump) {
    static char dump[4096];
    unsigned n = native_legacy_clients_dump(dump, sizeof dump);
    if (n) {
      at = put(out, at, cap, "[mfb clients]", 14);
      for (char *line = dump; *line && at + 130 < cap;) {
        char *end = strchr(line, '\n');
        if (end) *end = 0;
        at = put(out, at, cap, line, 120);
        if (!end) break;
        line = end + 1;
      }
    }
  }
  // The display object's properties now (refresh intervals, timing, scale): the lines the original driver published.
  if (&native_legacy_properties_now) {
    static char props[7168];
    unsigned n = native_legacy_properties_now(props, sizeof props);
    if (n) {
      at = put(out, at, cap, "[display]", 10);
      // The XML is one long line; 116 characters per row with a prefix, and a tag per key on its own row so refresh/timing keys stand out.
      for (unsigned i = 0; i < n && at + 130 < cap; i += 116) {
        char row[124];
        snprintf(row, sizeof row, "D%03u %.116s", i / 116, props + i);
        at = put(out, at, cap, row, sizeof row);
      }
    }
  }
  // The traced processes' threads with the highest context-switch rate (they are idle in every stack sample but woken hundreds of times a second).
  if (&boot_ui_trace_hot_rows) {
    static char hot[96][120];
    unsigned n = boot_ui_trace_hot_rows(hot, 96);
    if (n) {char head[64]; snprintf(head, sizeof head, "[hot] kernel slide=%lx", (unsigned long)vm_kernel_slide); at = put(out, at, cap, head, sizeof head);}
    for (unsigned i = 0; i < n; ++i) at = put(out, at, cap, hot[i], 120);
  }
  // The four newest ring submissions (fence, ring range, then the words the CP reads) and the first words of their IBs: all that the
  // logs keep, so a stalled fence behind newer submissions is still shown.
  if (&native_adreno_ring_log_count && native_adreno_ring_log_count) {
    const uint32_t newest = native_adreno_ring_log_count - 1;
    for (unsigned back = 0; back < 4 && back < native_adreno_ring_log_count; ++back) {
      const volatile uint32_t *r = native_adreno_ring_log[(newest - back) & 3];
      char row[130];
      snprintf(row, sizeof row, "[ring] fence=%u ring %x..%x words=%u", r[0], r[1], r[2], r[3]);
      at = put(out, at, cap, row, sizeof row);
      const uint32_t words = r[3] < 112 ? r[3] : 112;
      for (uint32_t i = 0; i < words; i += 8) {
        int n = snprintf(row, sizeof row, "R%03x", i);
        for (uint32_t k = i; k < i + 8 && k < words && n > 0 && n < 110; ++k) n += snprintf(row + n, sizeof row - n, " %08x", r[4 + k]);
        at = put(out, at, cap, row, sizeof row);
      }
    }
  }
  if (&native_adreno_ib_log_count && native_adreno_ib_log_count) {
    const uint32_t newest = native_adreno_ib_log_count - 1;
    for (unsigned back = 0; back < 4 && back < native_adreno_ib_log_count; ++back) {
      const volatile uint32_t *r = native_adreno_ib_log[(newest - back) & 3];
      char row[130];
      snprintf(row, sizeof row, "[ib] fence=%u iova=%x%08x bytes=%u", r[0], r[2], r[1], r[3]);
      at = put(out, at, cap, row, sizeof row);
      for (uint32_t i = 0; i < 28; i += 8) {
        int n = snprintf(row, sizeof row, "I%02x", i);
        for (uint32_t k = i; k < i + 8 && k < 28 && n > 0 && n < 110; ++k) n += snprintf(row + n, sizeof row - n, " %08x", r[4 + k]);
        at = put(out, at, cap, row, sizeof row);
      }
    }
  }
  // The fence page, word by word as DRAM holds it and as the CPU's cacheable alias reads it (the CP writes the timestamps with a GPU-side write).
  if (&native_adreno_fence_phys && native_adreno_fence_phys && &native_adreno_dram_read32 && native_adreno_dram_read32 && &native_adreno_cached_read32 &&
      native_adreno_cached_read32) {
    char row[130];
    int n = snprintf(row, sizeof row, "[fence page] pa=%llx dram:", (unsigned long long)native_adreno_fence_phys);
    for (unsigned w = 0; w < 8 && n > 0 && n < 110; ++w) {uint32_t v = 0xdead; native_adreno_dram_read32(native_adreno_fence_phys + 4 * w, &v); n += snprintf(row + n, sizeof row - n, " %x", v);}
    at = put(out, at, cap, row, sizeof row);
    n = snprintf(row, sizeof row, "[fence page] cached:");
    for (unsigned w = 0; w < 8 && n > 0 && n < 110; ++w) {uint32_t v = 0xdead; native_adreno_cached_read32(native_adreno_fence_phys + 4 * w, &v); n += snprintf(row + n, sizeof row - n, " %x", v);}
    at = put(out, at, cap, row, sizeof row);
  }
  // Kernel GPU methods by number: calls, failures, last status and total time (the calls of the last 2 s are the difference of two slots).
  if (&native_adreno_method_stats) {
    char row[130];
    int n = snprintf(row, sizeof row, "[gpu methods] n:calls/fail/us");
    for (unsigned m = 1; m < 20; ++m) {
      if (!native_adreno_method_stats[m][0]) continue;
      if (n > 100) {at = put(out, at, cap, row, sizeof row); n = snprintf(row, sizeof row, "[gpu methods+]");}
      n += snprintf(row + n, sizeof row - n, " %u:%u/%u/%u", m, native_adreno_method_stats[m][0], native_adreno_method_stats[m][1], native_adreno_method_stats[m][3]);
    }
    at = put(out, at, cap, row, sizeof row);
  }
  if (&native_adreno_vm_phase_us && (native_adreno_vm_phase_us[0][0] || native_adreno_vm_phase_us[1][0])) {
    char row[170];
    for (unsigned k = 0; k < 2; ++k) {
      const volatile uint64_t *p = native_adreno_vm_phase_us[k];
      if (!p[0]) continue;
      snprintf(row, sizeof row, "[vm %s] n=%llu us: observe1=%llu %s=%llu batch=%llu observe2=%llu %s=%llu max=%llu MiB=%llu", k ? "unmap" : "map",
               (unsigned long long)p[0], (unsigned long long)p[1], k ? "acquire" : "publish", (unsigned long long)p[2], (unsigned long long)p[3],
               (unsigned long long)p[4], k ? "retire" : "-", (unsigned long long)p[5], (unsigned long long)p[6], (unsigned long long)(p[7] >> 20));
      at = put(out, at, cap, row, sizeof row);
    }
  }
  // Per kind of VM change (NativeAdrenoVm.cpp native_adreno_vm_kind_us): count/total us/spans for owned maps, imports on the fast and
  // full alias path, unmaps by page TLBI and by ASID.
  if (&native_adreno_vm_kind_us) {
    static const char *const kinds[5] = {"owned", "import fast", "import full", "unmap page", "unmap asid"};
    char row[300];
    int n = snprintf(row, sizeof row, "[vm kinds]");
    for (unsigned k = 0; k < 5; ++k) {
      const volatile uint64_t *v = native_adreno_vm_kind_us[k];
      n += snprintf(row + n, sizeof row - (size_t)n, " | %s %llu/%lluus/%llu", kinds[k], (unsigned long long)v[0], (unsigned long long)v[1],
                    (unsigned long long)v[2]);
    }
    if (native_adreno_vm_kind_us[0][0] || native_adreno_vm_kind_us[1][0] || native_adreno_vm_kind_us[2][0]) at = put(out, at, cap, row, sizeof row);
  }
  // [gpu manifest] the buffer lists NativeMetal sent with its submissions (NativeAdrenoVm.cpp obs3AuditSubmit), for all processes and the
  // render server: submissions, with a list, complete ones (cache maintenance limited to the listed ranges); why the rest were not (r6 no
  // list: Method 5, r4 over 40 entries, r0 unresolved lease, r5 alias uncertain, r8 bad handle, r1-r3/r7 other client reasons); KiB the
  // full path cleans vs the listed ranges at submission, and at completion; the most entries in one list.
  if (&native_adreno_obs3_stats && native_adreno_obs3_stats[0][0]) {
    char row[300];
    for (unsigned k = 0; k < 2; ++k) {
      const volatile uint64_t *s = native_adreno_obs3_stats[k];
      if (!s[0]) continue;
      snprintf(row, sizeof row,
               "[gpu manifest %s] n=%llu listed=%llu complete=%llu | r6=%llu r4=%llu r0=%llu r5=%llu r8=%llu r1=%llu r2=%llu r3=%llu r7=%llu"
               " | submit KiB full=%llu listed=%llu | complete KiB full=%llu listed=%llu | max entries %llu",
               k ? "ws" : "all", (unsigned long long)s[0], (unsigned long long)s[1], (unsigned long long)s[2], (unsigned long long)s[3],
               (unsigned long long)s[8], (unsigned long long)s[4], (unsigned long long)s[9], (unsigned long long)s[11], (unsigned long long)s[5],
               (unsigned long long)s[6], (unsigned long long)s[7], (unsigned long long)s[10], (unsigned long long)s[12], (unsigned long long)s[13],
               (unsigned long long)s[16], (unsigned long long)s[17], (unsigned long long)s[19]);
      at = put(out, at, cap, row, sizeof row);
    }
  }
  // [gpu maint] cache-maintenance time by path (native_adreno_perf from [3045], NativeAdrenoVm.h native_adreno_maint_note): calls/total
  // us/slowest us for submissions on the listed ranges and on every mapping, retires likewise (+jobs), and the batched acquires done
  // outside the lock (+items).
  if (&native_adreno_perf && native_adreno_perf) {
    const volatile uint32_t *m = native_adreno_perf + 3045;
    static const char *const paths[5] = {"submit listed", "submit full", "retire listed", "retire full", "unlocked"};
    char row[300];
    int n = snprintf(row, sizeof row, "[gpu maint]");
    for (unsigned k = 0; k < 5; ++k, m += 4)
      n += snprintf(row + n, sizeof row - (size_t)n, " | %s %u/%uus/%u +%u", paths[k], m[0], m[1], m[2], m[3]);
    if (native_adreno_perf[3045] || native_adreno_perf[3049]) at = put(out, at, cap, row, sizeof row);
  }
  if (&native_adreno_bo_memory) {
    char row[200];
    snprintf(row, sizeof row, "[bo memory] system BOs %u (%u spans), in use %u MiB (peak %u), refused %u (last %x) | kernel-owned %u | import spans %u",
             native_adreno_bo_memory[0], native_adreno_bo_memory[1], native_adreno_bo_memory[4], native_adreno_bo_memory[5],
             native_adreno_bo_memory[2], native_adreno_bo_memory[3], native_adreno_bo_memory[6], native_adreno_bo_memory[7]);
    at = put(out, at, cap, row, sizeof row);
  }
  if (&native_adreno_pool_stats) {
    char row[200];
    snprintf(row, sizeof row, "[bo pool] %u MiB in %u chunks (reserve %x, wc %x), BOs %u, to system %u, in use %u MiB (peak %u)",
             native_adreno_pool_stats[0], native_adreno_pool_stats[7], native_adreno_pool_stats[5], native_adreno_pool_stats[6],
             native_adreno_pool_stats[1], native_adreno_pool_stats[2], native_adreno_pool_stats[3], native_adreno_pool_stats[4]);
    at = put(out, at, cap, row, sizeof row);
  }
  if (&native_gpu_uc && &native_gpu_uc_text && &native_gpu_power_stage) {
    char row[200];
    snprintf(row, sizeof row, "[gpu uc] stage %x | rounds %u/%u of 4, steps %u/%u, first error %x at step %u, burst %u of 32, system BOs %u, opened %u closed %u",
             native_gpu_power_stage, native_gpu_uc[6], native_gpu_uc[7], native_gpu_uc[8], native_gpu_uc[9], native_gpu_uc[10],
             native_gpu_uc[11], native_gpu_uc[12], native_gpu_uc[13], native_gpu_uc[14], native_gpu_uc[15]);
    at = put(out, at, cap, row, sizeof row);
    for (unsigned i = 0; i < 4; ++i)
      if (native_gpu_uc_text[i][0]) {
        snprintf(row, sizeof row, "[gpu uc] %.120s", native_gpu_uc_text[i]);
        at = put(out, at, cap, row, sizeof row);
      }
  }
  // GPU clients: name opens/refused/closes, live slot (- none), highest GPU address its mappings reached (MiB), last refusal.
  if (&native_adreno_client_log) {
    char row[400];
    size_t used = (size_t)snprintf(row, sizeof row, "[gpu clients]");
    for (unsigned i = 0; i < 8 && native_adreno_client_log[i].name[0] && used < sizeof row; ++i) {
      const struct native_adreno_client_record *r = &native_adreno_client_log[i];
      char slot[8];
      if (r->slot < 8) snprintf(slot, sizeof slot, "%u", r->slot); else snprintf(slot, sizeof slot, "-");
      used += (size_t)snprintf(row + used, sizeof row - used, " %.19s %u/%u/%u s%s %uM r%x", r->name, r->opens, r->refused, r->closes, slot,
                               r->peak_mib, r->last_refusal);
    }
    at = put(out, at, cap, row, sizeof row);
  }
  // [gpu windows]: per client window the mappings that fell outside it (count, last size KiB, last end MiB), the latest failed mount (stage 1 no free
  // slot, 2 core open, 3 window scope; status; slot; count), then one line per process other than the render server: why its Metal device failed.
  if (&native_adreno_window_overflow && &native_adreno_mount_fail) {
    char row[300];
    snprintf(row, sizeof row, "[gpu windows] ovf %u/%uK/%uM %u/%uK/%uM %u/%uK/%uM %u/%uK/%uM | mount fail stage %u st %x slot %u n %u",
             native_adreno_window_overflow[0][0], native_adreno_window_overflow[0][1], native_adreno_window_overflow[0][2],
             native_adreno_window_overflow[1][0], native_adreno_window_overflow[1][1], native_adreno_window_overflow[1][2],
             native_adreno_window_overflow[2][0], native_adreno_window_overflow[2][1], native_adreno_window_overflow[2][2],
             native_adreno_window_overflow[3][0], native_adreno_window_overflow[3][1], native_adreno_window_overflow[3][2],
             native_adreno_mount_fail[0], native_adreno_mount_fail[1], native_adreno_mount_fail[2], native_adreno_mount_fail[3]);
    at = put(out, at, cap, row, sizeof row);
    if (&native_adreno_client_text)
      for (unsigned i = 0; i < 8 && native_adreno_client_text[i].name[0]; ++i) {
        snprintf(row, sizeof row, "[gpu client text] %.19s: %.63s", native_adreno_client_text[i].name, native_adreno_client_text[i].text);
        at = put(out, at, cap, row, sizeof row);
      }
  }
  // [gpu tables] (sheng's row): the table mode (1 the CPU switches TTBR0 with the GPU idle, 2 the CP in the ring), the CP aperture call's
  // availability and result and the CP switch check (IOReturn), then switches by the CP and by the CPU, address spaces made, freed,
  // live and peak, the last failure (IOReturn; bit 31: a free) and the step a failed make stopped at, then the table pages taken on
  // demand (live, taken, freed, refused by the system), the GPU address size (ias) and the pool's chunks (live, made, freed, out of room).
  if (&native_adreno_table_switches) {
    char row[240];
    snprintf(row, sizeof row, "[gpu tables] mode %u aperture %x/%x check %x | cp %u cpu %u made %u freed %u live %u peak %u fail %x step %u | pages %u taken %u freed %u refused %u ias %u",
             &native_adreno_cp_aperture ? native_adreno_cp_aperture[3] : 0, &native_adreno_cp_aperture ? native_adreno_cp_aperture[0] : 0,
             &native_adreno_cp_aperture ? native_adreno_cp_aperture[1] : 0, &native_adreno_cp_aperture ? native_adreno_cp_aperture[2] : 0,
             native_adreno_table_switches[0], native_adreno_table_switches[1], native_adreno_table_switches[2],
             native_adreno_table_switches[3], native_adreno_table_switches[4], native_adreno_table_switches[5],
             native_adreno_table_switches[6], native_adreno_table_switches[7], &native_adreno_table_pages ? native_adreno_table_pages[0] : 0,
             &native_adreno_table_pages ? native_adreno_table_pages[1] : 0, &native_adreno_table_pages ? native_adreno_table_pages[2] : 0,
             &native_adreno_table_pages ? native_adreno_table_pages[3] : 0, &NativeAdrenoGpuContextInputBits ? NativeAdrenoGpuContextInputBits() : 0);
    at = put(out, at, cap, row, sizeof row);
  }
  // [gpu preempt] (sheng's row): the CP switch between the two rings (NativeAdrenoPreempt): counters, the ring the CP runs, a switch in
  // flight, the control register now, checkCpSwitch's steps, the rings' records, then the board's CP_SW interrupts (GpuPowerProbe.cpp
  // native_gpu_preempt [1..2]) and its setup ([0] setPreemption, [3] ring 1 attach, [4..5] setPreempt).
  if (&native_adreno_preempt_stats) {
    uint32_t v[26] = {0};
    char row[420];
    const bool on = native_adreno_preempt_stats(v);
    snprintf(row, sizeof row, "[gpu preempt] %s trig %u done %u skip %u fault %u disjoint %u wptr %u last %uus | loaded %u flight %u cntl %x | check %x %x %x %x %x f%u | dead %u rescues %u | rec0 rptr %x wptr %x err %x info %x | rec1 rptr %x wptr %x err %x info %x | cpsw irq %u last %x | switches logged %u | setup %x ring1 %x set %x/%x",
             on ? "on" : "off/busy", v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7], v[8], v[9], v[10], v[11], v[12], v[13], v[14], v[15], v[16], v[17], v[18], v[19], v[20], v[21], v[22], v[23], v[24], v[25],
             &native_gpu_preempt ? native_gpu_preempt[1] : 0, &native_gpu_preempt ? native_gpu_preempt[2] : 0,
             &native_adreno_switch_count ? native_adreno_switch_count : 0, &native_gpu_preempt ? native_gpu_preempt[0] : 0,
             &native_gpu_preempt ? native_gpu_preempt[3] : 0, &native_gpu_preempt ? native_gpu_preempt[4] : 0, &native_gpu_preempt ? native_gpu_preempt[5] : 0);
    at = put(out, at, cap, row, sizeof row);
    // The newest three switches (NativeAdrenoPreempt openEvent/closeEvent): [0] number, [1..2] trigger us, [3..4] end us, [5] from | to << 8 |
    // outcome << 16, [6] CNTL after the trigger, [7] CNTL, [8] RBBM_STATUS, [9] INT_0_STATUS, [10] HW fault, [11] RPTR | WPTR << 16 at the end,
    // [12..19] both records (rptr, wptr, errno, info) at the trigger, [20..27] at the end, [28..33] ring progress at a timeout.
    if (&native_adreno_switch_log && &native_adreno_switch_count) {
      const uint32_t n = native_adreno_switch_count;
      for (uint32_t k = n > 3 ? n - 3 : 0; k < n; ++k) {
        char srow[400];
        volatile uint32_t *r = native_adreno_switch_log[k & 15];
        int w = snprintf(srow, sizeof srow, "[gpu switch] #%u", r[0]);
        for (unsigned i = 1; i < 34 && w > 0 && (size_t)w < sizeof srow; ++i) w += snprintf(srow + w, sizeof srow - (size_t)w, " %x", r[i]);
        at = put(out, at, cap, srow, sizeof srow);
      }
    }
    // A switch the CP never finished (NativeAdrenoSubmit::driveSwitch): the stall words, then CNTL and from/to, then the ring's progress.
    if (&native_adreno_switch_timeout && &native_adreno_switch_timeouts && native_adreno_switch_timeouts) {
      for (unsigned e = 0; e < 2 && e < native_adreno_switch_timeouts; ++e) {
        char trow[360];
        int w = snprintf(trow, sizeof trow, "[gpu switch timeout] %u of %u:", e + 1, native_adreno_switch_timeouts);
        for (unsigned k = 0; k < 30 && w > 0 && (size_t)w < sizeof trow; ++k)
          w += snprintf(trow + w, sizeof trow - (size_t)w, "%s%x", k == 24 ? " | " : " ", native_adreno_switch_timeout[e][k]);
        at = put(out, at, cap, trow, sizeof trow);
      }
    }
    // The newest six GPU priority requests: pid, foreground/background priority (MTLGPUPriority numbering), the task's GPU role then,
    // and how many times that connection had asked before.
    if (&native_adreno_prio_count && native_adreno_prio_count) {
      char prio[200]; const uint32_t n = native_adreno_prio_count;
      int w = snprintf(prio, sizeof prio, "[gpu prio] n=%u", n);
      for (uint32_t k = 0; k < 6 && k < n && w > 0 && (size_t)w < sizeof prio; ++k) {
        volatile uint32_t *r = native_adreno_prio_log[(n - 1 - k) & 31];
        w += snprintf(prio + w, sizeof prio - (size_t)w, " %u:%u/%u r%u t%u", r[0], r[1], r[2], r[3], r[5]);
      }
      at = put(out, at, cap, prio, sizeof prio);
    }
  }
  // [gpu recovery] (sheng's row, without the board restart: this board registers none): msm hangcheck (NativeAdrenoSubmit::recover):
  // hangs found, restarts, failed restarts, the last hung fence, the last restart's IOReturn, submissions replayed, hangs with a guilty
  // job, hangs of the kernel's VM; then the SMMU faults ended before a restart and the last one's FSR, FAR (hi:lo) and FSYNR0.
  if (&native_adreno_recovery && (native_adreno_recovery[0] || (&native_adreno_recovery_fault && native_adreno_recovery_fault[0]))) {
    char row[240];
    snprintf(row, sizeof row, "[gpu recovery] hangs %u restarts %u failed %u fence %u status %x replayed %u guilty %u kernel %u | faults ended %u last fsr %x far %x:%x fsynr %x",
             native_adreno_recovery[0], native_adreno_recovery[1], native_adreno_recovery[2], native_adreno_recovery[3],
             native_adreno_recovery[4], native_adreno_recovery[5], native_adreno_recovery[6], native_adreno_recovery[7],
             &native_adreno_recovery_fault ? native_adreno_recovery_fault[0] : 0, &native_adreno_recovery_fault ? native_adreno_recovery_fault[1] : 0,
             &native_adreno_recovery_fault ? native_adreno_recovery_fault[3] : 0, &native_adreno_recovery_fault ? native_adreno_recovery_fault[2] : 0,
             &native_adreno_recovery_fault ? native_adreno_recovery_fault[4] : 0);
    at = put(out, at, cap, row, sizeof row);
  }
  // [cpu top] CPU time per process (CpuTopProbe.cpp): the 12 with the most since they started, the 12 busiest in the last minute, then the
  // 18 busiest and the total over the last 10 s.
  if (&cpu_top_rows) {
    // On the heap: up to 12 rows with the 10 s window, and __DATA has no room for a larger array.
    static char (*top)[160];
    if (!top) top = (char (*)[160])IOMallocZero(12 * 160);
    const unsigned n = top ? cpu_top_rows(top, 12) : 0;
    for (unsigned i = 0; i < n; ++i) at = put(out, at, cap, top[i], 160);
  }
  // [gpu hang power] the GPU around each of the first four hangs (NativeAdrenoPublish.cpp native_adreno_hang_power): busy share over
  // the last 500 ms hangcheck window (permille, GMU busy counter), the governor's level and MHz, its votes, longest vote and the time
  // since the last one ended, then the stalled job's age, the level it was submitted at, its fence and queue.
  if (&native_adreno_hang_power) {
    for (unsigned i = 0; i < 4 && native_adreno_hang_power[i][0]; ++i) {
      const volatile uint32_t *h = native_adreno_hang_power[i];
      char row[200];
      snprintf(row, sizeof row, "[gpu hang power] #%u busy %u/1000 of %ums | level %u %uMHz votes %u longest %uus last %ums ago | job fence %u age %ums level %u queue %x",
               h[0], h[1], h[2], h[3], h[4], h[5], h[6], h[7], h[10], h[8], h[9], h[11]);
      at = put(out, at, cap, row, sizeof row);
    }
  }
  // [gpu passes] NativeMetal's GPU time by encoder (native_adreno_perf[0..31], from NativeAdrenoUserClient.cpp), for the render server and the
  // other clients: command buffers, render passes (with a clear: until the clears were done; from 1 MP on, and
  // of those the ones into an uncompressed shared surface), compute and blit encoders,
  // each n/ms, then mean area and the longest pass.
  if (&native_adreno_perf && native_adreno_perf) {
    for (unsigned r = 0; r < 2; ++r) {
      const volatile uint32_t *p = native_adreno_perf + 16 * r;
      if (!p[0]) continue;
      char row[300];
      snprintf(row, sizeof row, "[gpu passes] %s cbs %u/%ums | passes %u/%ums clear %u/%ums >=1MP %u/%ums (screen buffer %u/%ums) mean %ukpx longest %uus | compute %u/%ums blit %u/%ums",
               r ? "others" : "server", p[0], p[1] / 1000, p[2], p[3] / 1000, p[4], p[5] / 1000, p[6], p[7] / 1000, p[8], p[9] / 1000,
               p[2] ? (uint32_t)((uint64_t)p[10] * 10 / p[2]) : 0, p[15], p[11], p[12] / 1000, p[13], p[14] / 1000);
      at = put(out, at, cap, row, sizeof row);
    }
  }
  // [gpu proc time] GPU time by process from the CP's job stamps (native_adreno_perf from [1320]: 8 rows of pid, name, then jobs, us,
  // jobs over 8 and 16 ms, the longest; pid 0 = every process without a row).
  if (&native_adreno_perf && native_adreno_perf) {
    for (unsigned r = 0; r < 8; ++r) {
      const volatile uint32_t *q = native_adreno_perf + 1320 + 54 * r;
      if (!q[6]) continue;
      char name[21] = {};
      for (unsigned i = 0; i < 20; ++i) name[i] = ((const volatile char *)(q + 1))[i];
      char row[320];
      snprintf(row, sizeof row, "[gpu proc time] %u %.20s jobs %u gpu %ums mean %uus | >8ms %u >16ms %u longest %uus", q[0], q[0] ? name : "(others)",
               q[6], q[7] / 1000, q[7] / q[6], q[8], q[9], q[10]);
      at = put(out, at, cap, row, sizeof row);
      // NativeMetal's emitter counters for the same process (EMIT): passes and their area, color clears and area, barriers by
      // source (pass end, after clears, NM_CMD_BARRIER, fences, buffer fills; the rest come from IB segments, copies and mipmaps),
      // WFIs, draws, dispatches, blits, state loads, kdwords.
      const volatile uint32_t *e = q + 22;
      if (e[0] || e[9] || e[10]) {
        snprintf(row, sizeof row, "[gpu proc emit] %u passes %u %uMP clears %u %uMP | barriers %u: pass end %u clear %u explicit %u fence %u fill %u | wfi %u | draws %u cs %u blits %u loads %u kdw %u",
                 q[0], e[0], e[1] / 1000, e[2], e[3] / 1000, e[5], e[12], e[13], e[6], e[7], e[4], e[8], e[9], e[10], e[11], e[14], e[15] / 1000);
        at = put(out, at, cap, row, sizeof row);
      }
      // GMEM tiles its passes would take (GTIL): passes and their area by 1, 2-4, 5-16, 17+ tiles, plan failures, then passes
      // with depth, loading color, storing no color, rendering to UBWC color, clearing color, small (1-4 tile) passes that load, and all tiles.
      const volatile uint32_t *g = q + 38;
      if (g[0] || g[1] || g[2] || g[3] || g[8]) {
        snprintf(row, sizeof row, "[gpu proc tiles] %u passes/MP by tiles: 1t %u/%u.%u 2-4t %u/%u.%u 5-16t %u/%u.%u 17+t %u/%u.%u failed %u | depth %u load %u small-load %u transient %u ubwc %u clear %u | tiles %u",
                 q[0], g[0], g[4] / 1000, g[4] / 100 % 10, g[1], g[5] / 1000, g[5] / 100 % 10, g[2], g[6] / 1000, g[6] / 100 % 10, g[3],
                 g[7] / 1000, g[7] / 100 % 10, g[8], g[9], g[10], g[14], g[11], g[12], g[13], g[15]);
        at = put(out, at, cap, row, sizeof row);
      }
    }
  }
  // [gpu cs] compute kernels that dispatched 1024-thread groups, newest 8 (native_adreno_perf from [1752]: a count, then rows of pid,
  // grid and group size as 16-bit pairs, the function name).
  if (&native_adreno_perf && native_adreno_perf && native_adreno_perf[1752]) {
    const uint32_t n = native_adreno_perf[1752];
    for (uint32_t k = n > 8 ? n - 8 : 0; k < n; ++k) {
      const volatile uint32_t *q = native_adreno_perf + 1753 + 17 * (k % 8);
      char name[53] = {};
      for (unsigned i = 0; i < 52; ++i) name[i] = ((const volatile char *)(q + 4))[i];
      char row[200];
      snprintf(row, sizeof row, "[gpu cs] #%u pid %u grid %ux%ux%u group %ux%ux%u %.52s", k + 1, q[0], q[1] & 0xffff, q[1] >> 16, q[2] & 0xffff,
               q[2] >> 16, q[3] & 0xffff, q[3] >> 16, name);
      at = put(out, at, cap, row, sizeof row);
    }
  }
  // [gpu view peaks] the most BO view memory (CPU mappings of GPU buffers, billed to the footprint) each process name held at once:
  // native_adreno_perf from [2917], 16 rows of name, peak KiB, views then, largest single view KiB.
  if (&native_adreno_perf && native_adreno_perf && native_adreno_perf[2917]) {
    char row[320];
    int n = snprintf(row, sizeof row, "[gpu view peaks] name peakKiB/views/largestKiB:");
    for (unsigned r = 0; r < 16; ++r) {
      const volatile uint32_t *q = native_adreno_perf + 2917 + 8 * r;
      if (!q[0]) continue;
      char name[21] = {};
      for (unsigned i = 0; i < 20; ++i) name[i] = ((const volatile char *)q)[i];
      if (n > 230) {at = put(out, at, cap, row, sizeof row); n = snprintf(row, sizeof row, "[gpu view peaks] +");}
      n += snprintf(row + n, sizeof row - (size_t)n, " %.16s %u/%u/%u", name, q[5], q[6], q[7]);
    }
    at = put(out, at, cap, row, sizeof row);
  }
  // [gpu long sh] the long job's compute shader (native_adreno_perf from [1889]): SP_CS_BASE, SP_CS_INSTR_SIZE, words read, then the
  // words 16 to a row (ir3-disasm them on the host).
  if (&native_adreno_perf && native_adreno_perf && native_adreno_perf[1892]) {
    const volatile uint32_t *sh = native_adreno_perf + 1889;
    char row[200];
    snprintf(row, sizeof row, "[gpu long sh] base %x%08x instr size %x | %u words", sh[1], sh[0], sh[2], sh[3]);
    at = put(out, at, cap, row, sizeof row);
    for (unsigned i = 0; i < sh[3] && i < 1024; i += 16) {
      int n = snprintf(row, sizeof row, "[gpu long sh] %03x:", i);
      for (unsigned k = i; k < i + 16 && n > 0 && (size_t)n < sizeof row; ++k) n += snprintf(row + n, sizeof row - n, " %x", sh[4 + k]);
      at = put(out, at, cap, row, sizeof row);
    }
  }
  // [gpu long ib] the command words of the newest job over 100 ms (NativeAdrenoSubmit.cpp captureLongJob, native_adreno_perf from [33]):
  // fence, us, pid, the IB1's dwords, then its words 16 to a row (up to 1024), then those of the first IB2 it calls (up to 256).
  if (&native_adreno_perf && native_adreno_perf && native_adreno_perf[32]) {
    const volatile uint32_t *c = native_adreno_perf + 33;
    char row[200];
    snprintf(row, sizeof row, "[gpu long ib] captures %u | fence %u us %u pid %u | ib1 %u dwords, %u read | ib2 %u dwords, %u read",
             native_adreno_perf[32], c[0], c[1], c[2], c[3], c[4], c[1029], c[1030]);
    at = put(out, at, cap, row, sizeof row);
    for (unsigned part = 0; part < 2; ++part) {
      const unsigned first = part ? 1031 : 5, count = part ? c[1030] : c[4], max = part ? 256u : 1024u;
      for (unsigned i = 0; i < count && i < max; i += 16) {
        int n = snprintf(row, sizeof row, "[gpu long ib%u] %03x:", part + 1, i);
        for (unsigned k = i; k < i + 16 && k < count && n > 0 && (size_t)n < sizeof row; ++k) n += snprintf(row + n, sizeof row - n, " %x", c[first + k]);
        at = put(out, at, cap, row, sizeof row);
      }
    }
  }
  if (&native_adreno_metal_askers) {
    char row[400];
    size_t used = (size_t)snprintf(row, sizeof row, "[metal askers]");
    for (unsigned i = 0; i < 12 && native_adreno_metal_askers[i].name[0] && used < sizeof row; ++i)
      used += (size_t)snprintf(row + used, sizeof row - used, " %.19s:%u", native_adreno_metal_askers[i].name, native_adreno_metal_askers[i].reads);
    at = put(out, at, cap, row, sizeof row);
  }
  // The IO-coherence proof (GpuPowerProbe coherenceProbe) and the maintenance passes it saved: map, unmap, submission, completion.
  if (&native_gpu_coherence_row && native_gpu_coherence_row[0]) {
    char row[300];
    snprintf(row, sizeof row, "[coherence] %.110s | on=%u skipped map=%u unmap=%u submit=%u complete=%u | fence pauses slept=%llu spun=%llu timed out=%llu",
             native_gpu_coherence_row,
             &native_adreno_io_coherent ? native_adreno_io_coherent : 0, &native_adreno_coherent_skips ? native_adreno_coherent_skips[0] : 0,
             &native_adreno_coherent_skips ? native_adreno_coherent_skips[1] : 0, &native_adreno_coherent_skips ? native_adreno_coherent_skips[2] : 0,
             &native_adreno_coherent_skips ? native_adreno_coherent_skips[3] : 0,
             (unsigned long long)(&native_gpu_idle_sleeps ? native_gpu_idle_sleeps : 0), (unsigned long long)(&native_gpu_idle_spins ? native_gpu_idle_spins : 0),
             (unsigned long long)(&native_gpu_idle_timeouts ? native_gpu_idle_timeouts : 0));
    at = put(out, at, cap, row, sizeof row);
  }
  // Edge contacts (drivers/ShengHidInput edge::): wrapper installed, contacts begun, of them from an edge, events skipped.
  if (&native_touch_edge_stats) {
    char row[100];
    snprintf(row, sizeof row, "[touch edge] installed=%u contacts=%u from_edge=%u skipped=%u", native_touch_edge_stats[0],
             native_touch_edge_stats[1], native_touch_edge_stats[2], native_touch_edge_stats[3]);
    at = put(out, at, cap, row, sizeof row);
  }
  // Multi-finger reports (drivers/ShengHidInput): reports with two or more fingers down, the most at once, lifts of vanished fingers.
  if (&native_touch_hid_multi) {
    char row[80];
    snprintf(row, sizeof row, "[touch multi] reports=%u max=%u lifts=%u", native_touch_hid_multi[0], native_touch_hid_multi[1],
             native_touch_hid_multi[2]);
    at = put(out, at, cap, row, sizeof row);
  }
  // IBs per GPU submission: submissions, IBs, the most in one, and those with more than 16 (a frame used to be split at 16).
  if (&native_adreno_submit_ibs) {
    char row[120];
    snprintf(row, sizeof row, "[gpu ibs] submissions=%u ibs=%u max=%u over16=%u", native_adreno_submit_ibs[0], native_adreno_submit_ibs[1],
             native_adreno_submit_ibs[2], native_adreno_submit_ibs[3]);
    at = put(out, at, cap, row, sizeof row);
  }
  // The submissions' write-combine work: audits (gpu-audit=1), the IBs and KiB compared in them and the lines found dirty, what the comparison
  // called dirty in a page made dirty for it and right after (64,0 when it works; 0,0 when it did not run), pages set back to
  // write-combined, the re-assertion's total time, and the CPU cache maintenance passes (count, total ms, MiB).
  if (&native_adreno_wc_audit && &native_adreno_reassert_ticks && &native_adreno_cache_stats) {
    uint64_t f = 0;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f));
    if (!f) f = 19200000;
    char row[300];
    snprintf(row, sizeof row, "[wc] audited=%u ibs=%u KiB=%u dirty=%u stale=%u control=%u,%u/64 reset=%u reassert_ms=%llu | maintenance passes=%llu ms=%llu MiB=%llu",
             native_adreno_wc_audit[0], &native_adreno_wc_seen ? native_adreno_wc_seen[0] : 0, native_adreno_wc_audit[1] >> 4,
             native_adreno_wc_audit[2], native_adreno_wc_audit[3],
             &native_adreno_audit_control ? native_adreno_audit_control[0] : 0, &native_adreno_audit_control ? native_adreno_audit_control[1] : 0,
             native_adreno_wc_audit[5],
             (unsigned long long)(native_adreno_reassert_ticks * 1000 / f), (unsigned long long)native_adreno_cache_stats[3],
             (unsigned long long)(native_adreno_cache_stats[0] * 1000 / f), (unsigned long long)(native_adreno_cache_stats[1] >> 20));
    at = put(out, at, cap, row, sizeof row);
    // The looks at the clients' own mappings of their write-combined buffers (gpu-audit=1): cached=0 counts only with buffers and KiB above
    // 0 and both control numbers equal (the status page, which must read cacheable). distrusted: the submission that ended the trust.
    if (&native_adreno_wc_seen && native_adreno_wc_seen[1]) {
      const volatile uint32_t *n = native_adreno_wc_seen;
      snprintf(row, sizeof row, "[wc own] looks=%u buffers=%u KiB=%u cached_pages=%u pid=%u | not mapped KiB=%u buffers=%u foreign_pages=%u | control=%u/%u distrusted=%u",
               n[1], n[2], n[3], n[4], n[10], n[5], n[7], n[6], n[9], n[8], &native_adreno_wc_distrusted ? native_adreno_wc_distrusted : 0);
      at = put(out, at, cap, row, sizeof row);
    }
  }
  // CPU clusters and L3 as voted (CpuFreqProbe, refreshed every round) and the GPU's initial HFI perf/bandwidth vote.
  if (&native_cpufreq_row && native_cpufreq_row[0]) {
    char row[200];
    snprintf(row, sizeof row, "[clocks] %.118s | gpu perf %u bw %u", native_cpufreq_row, &native_gpu_perf_vote ? native_gpu_perf_vote[0] : 0,
             &native_gpu_perf_vote ? native_gpu_perf_vote[1] : 0);
    at = put(out, at, cap, row, sizeof row);
    if (&native_cpufreq_gov && (native_cpufreq_gov[1] || native_cpufreq_gov[4] || native_cpufreq_gov[7])) {
      snprintf(row, sizeof row, "[cpu gov] d0 changes=%u mhz=%u busy=%u%% | d1 changes=%u mhz=%u busy=%u%% | d2 changes=%u mhz=%u busy=%u%% | boosts=%u frame=%u/%uw",
               native_cpufreq_gov[0], native_cpufreq_gov[1], native_cpufreq_gov[2], native_cpufreq_gov[3], native_cpufreq_gov[4],
               native_cpufreq_gov[5], native_cpufreq_gov[6], native_cpufreq_gov[7], native_cpufreq_gov[8],
               &native_cpufreq_boosts ? native_cpufreq_boosts : 0, &native_cpufreq_frame ? native_cpufreq_frame[0] : 0,
               &native_cpufreq_frame ? native_cpufreq_frame[1] : 0);
      at = put(out, at, cap, row, sizeof row);
      if (&native_cpufreq_throttle) {
        const volatile uint32_t *th = native_cpufreq_throttle;
        snprintf(row, sizeof row, "[cpu throttle] busy/throttled windows, lowest MHz: d0 %u/%u %u | d1 %u/%u %u | d2 %u/%u %u",
                 th[0], th[1], th[2], th[3], th[4], th[5], th[6], th[7], th[8]);
        at = put(out, at, cap, row, sizeof row);
      }
    }
    // [mem use] MiB now: free, wired, app memory; compressed (what it was, what it takes); compressor segments swapped to storage;
    // kills since boot by cause: memory short, over its own limit, compressor or cache thrashing, other; of these in the foreground.
    {
      uint32_t kills[4] = {0}, front = 0;
      for (unsigned band = 0; band < 211; ++band) {
        for (unsigned i = 0; i < 16; ++i) {
          const uint32_t n = memorystatus_kill_counts[band][i], cause = i < 8 ? i + 1 : i + 2;
          if (!n) continue;
          kills[cause == 4 || cause == 14 || cause == 15 ? 0 : cause == 2 || cause == 7 ? 1
                : cause == 5 || cause == 6 || (cause >= 11 && cause <= 13) ? 2 : 3] += n;
          if (band >= 100) front += n;
        }
      }
      char line[220];
      snprintf(line, sizeof line, "[mem use] free %u wired %u app %u | compressed %u in %u | swapped segs %u of %u | kills short %u limit %u thrash %u other %u front %u",
               vm_page_free_count >> 6, vm_page_wire_count >> 6, vm_page_anonymous_count >> 6, c_segment_pages_compressed >> 6,
               vm_compressor_pool_size() >> 6, c_swappedout_count + c_swappedout_sparse_count, c_segment_count,
               kills[0], kills[1], kills[2], kills[3], front);
      at = put(out, at, cap, line, sizeof line);
    }
    // [mem] the CPUs' L3 and DDR votes; [mem bench] the memory timing around the first ones; [ufs link] the UniPro link (MemVotes.h).
    if (&native_perf_rows && native_perf_rows) {
      static const char *const kPerf[3] = {"[mem]", "[mem bench]", "[ufs link]"};
      for (unsigned i = 0; i < 3; ++i) {
        if (!native_perf_rows[i][0]) continue;
        char line[220];
        snprintf(line, sizeof line, "%s %.199s", kPerf[i], native_perf_rows[i]);
        at = put(out, at, cap, line, sizeof line);
      }
    }
    // [irq] interrupts since boot, to find storms and polling: the 16 busiest SPIs (GIC INTID = DT SPI + 32) and per core the
    // architectural timer and IPIs (SGI 0) taken. Rates: difference two rows against their uptime.
    if (&armcpu_spi_count) {
      uint32_t ids[16] = {0}; uint64_t counts[16] = {0}; uint64_t total = 0;
      for (uint32_t id = 32; id < 1020; ++id) {
        const uint64_t c = armcpu_spi_count(id);
        if (!c) continue;
        total += c;
        unsigned k = 16;
        while (k > 0 && counts[k - 1] < c) --k;
        if (k >= 16) continue;
        for (unsigned j = 15; j > k; --j) {counts[j] = counts[j - 1]; ids[j] = ids[j - 1];}
        counts[k] = c; ids[k] = id;
      }
      int n = snprintf(row, sizeof row, "[irq] spi total=%llu top:", (unsigned long long)total);
      for (unsigned k = 0; k < 16 && counts[k] && n > 0 && n < (int)sizeof row - 24; ++k)
        n += snprintf(row + n, sizeof row - n, " %u:%llu", ids[k], (unsigned long long)counts[k]);
      at = put(out, at, cap, row, sizeof row);
    }
    // [ufs] the storage driver's counters since boot (fields: NativeUfs.cpp native_ufs_stats_text), split before irqs=; [ufs store]
    // the Data store's reads, writes and cache flushes: count/ms, and the longest single call in us.
    if (&native_ufs_stats_text) {
      char ufs[640];
      native_ufs_stats_text(ufs, sizeof ufs);
      char *split = NULL;
      for (char *c = ufs; *c && !split; ++c) if (!strncmp(c, " irqs=", 6)) split = c;
      if (split) *split = 0;
      at = put(out, at, cap, ufs, sizeof ufs);
      if (split) {split[0] = '['; char more[400]; snprintf(more, sizeof more, "[ufs+] %s", split + 1); at = put(out, at, cap, more, sizeof more);}
    }
    if (&native_ufs_store_rd_ops) {
      uint64_t r = 0, w = 0, f = 0, m = 0;
      absolutetime_to_nanoseconds(native_ufs_store_rd_ticks, &r); absolutetime_to_nanoseconds(native_ufs_store_wr_ticks, &w);
      absolutetime_to_nanoseconds(native_ufs_store_sync_ticks, &f); absolutetime_to_nanoseconds(native_ufs_store_max_ticks, &m);
      snprintf(row, sizeof row, "[ufs store] rd %llu/%llums wr %llu/%llums sync %llu/%llums max %lluus",
               (unsigned long long)native_ufs_store_rd_ops, (unsigned long long)(r / 1000000), (unsigned long long)native_ufs_store_wr_ops,
               (unsigned long long)(w / 1000000), (unsigned long long)native_ufs_store_sync_ops, (unsigned long long)(f / 1000000),
               (unsigned long long)(m / 1000));
      at = put(out, at, cap, row, sizeof row);
    }
    // [ufs root] root window time in the device reads and in the block integrity checks (SHA-256), ms since boot.
    if (&native_ufs_read_ticks && &native_ufs_verify_ticks) {
      uint64_t r = 0, v = 0;
      absolutetime_to_nanoseconds(native_ufs_read_ticks, &r); absolutetime_to_nanoseconds(native_ufs_verify_ticks, &v);
      snprintf(row, sizeof row, "[ufs root] read %llums verify %llums", (unsigned long long)(r / 1000000), (unsigned long long)(v / 1000000));
      at = put(out, at, cap, row, sizeof row);
    }
    // [ufs who] root window reads since boot by window and by calling process: MiB/requests.
    if (&native_ufs_window_text) {
      char who[600]; native_ufs_window_text(who, sizeof who);
      char *mid = NULL;
      for (char *c = who; *c && !mid; ++c) if (!strncmp(c, " | procs:", 9)) mid = c;
      if (mid) *mid = 0;
      char line[620]; snprintf(line, sizeof line, "[ufs who] %s", who); at = put(out, at, cap, line, sizeof line);
      if (mid) {snprintf(line, sizeof line, "[ufs who+] %s", mid + 3); at = put(out, at, cap, line, sizeof line);}
    }
    if (&boot_lsstore_watch) {
      boot_lsstore_watch();
      char lsrow[300];
      if (boot_lsstore_row(lsrow, sizeof lsrow)) at = put(out, at, cap, lsrow, sizeof lsrow);
    }
    if (&boot_kthread_cpu_rows) {
      static char (*krows)[120];
      if (!krows) krows = (char (*)[120])IOMalloc(120 * 13);
      const unsigned kn = krows ? boot_kthread_cpu_rows(krows, 13) : 0;
      for (unsigned i = 0; i < kn; ++i) at = put(out, at, cap, krows[i], 120);
    }
    if (&armcpu_core_timer && &armcpu_core_sgi) {
      snprintf(row, sizeof row, "[irq cpu] timer %u %u %u %u %u %u %u %u | ipi %u %u %u %u %u %u %u %u",
               armcpu_core_timer[0], armcpu_core_timer[1], armcpu_core_timer[2], armcpu_core_timer[3], armcpu_core_timer[4],
               armcpu_core_timer[5], armcpu_core_timer[6], armcpu_core_timer[7], armcpu_core_sgi[0], armcpu_core_sgi[1], armcpu_core_sgi[2],
               armcpu_core_sgi[3], armcpu_core_sgi[4], armcpu_core_sgi[5], armcpu_core_sgi[6], armcpu_core_sgi[7]);
      at = put(out, at, cap, row, sizeof row);
    }
    if (&native_gpu_dcvs && native_gpu_dcvs[0]) {
      // The eight highest levels of the table the GMU was given, by their MHz.
      int n = snprintf(row, sizeof row, "[gpu dcvs] level=%u changes=%u failed=%u busy=%u%% at", native_gpu_dcvs[1], native_gpu_dcvs[2],
                       native_gpu_dcvs[3], native_gpu_dcvs[4]);
      for (unsigned i = 0; i < 8 && n > 0 && n < (int)sizeof row - 60; ++i)
        n += snprintf(row + n, sizeof row - (size_t)n, " %u:%u", &native_gpu_dcvs_mhz ? native_gpu_dcvs_mhz(i) : 0, native_gpu_dcvs[5 + i]);
      if (n > 0 && n < (int)sizeof row) snprintf(row + n, sizeof row - (size_t)n, " boosts touch=%u wake=%u", native_gpu_dcvs[13], native_gpu_dcvs[14]);
      at = put(out, at, cap, row, sizeof row);
      if (&native_gpu_windows && native_gpu_windows[0]) {
        const volatile uint32_t *w = native_gpu_windows;
        snprintf(row, sizeof row, "[gpu load] windows with work %u: busy <25%% %u <50%% %u <85%% %u >=85%% %u (at ceiling %u, level %u) longest busy run %ums",
                 w[0], w[1], w[2], w[3], w[4], w[5], w[7], w[6]);
        at = put(out, at, cap, row, sizeof row);
      }
      // [gpu thermal] T45: TSENS temperatures in tenths of a degree (- without a reading) and the governor's thermal cap.
      if (&native_gpu_thermal && native_gpu_thermal) {
        const volatile int32_t *th = native_gpu_thermal;
        #define DECI(v) ((v) == INT32_MIN ? -9999 : (v) / 100)
        snprintf(row, sizeof row, "[gpu thermal] stage=%d samples=%d gpu=%d peak=%d cpu=%d peak=%d ddr=%d aoss=%d (0.1C) cap=%d capped=%d tier changes=%d max tier=%d ctrl=%x/%x",
                 th[0], th[1], DECI(th[2]), DECI(th[3]), DECI(th[4]), DECI(th[5]), DECI(th[6]), DECI(th[7]), th[8], th[9], th[10], th[11],
                 (unsigned)th[12], (unsigned)th[13]);
        at = put(out, at, cap, row, sizeof row);
        for (unsigned c = 0; c < 2; ++c) {
          int n = snprintf(row, sizeof row, "[gpu thermal raw] tsens%u C:", c);
          for (unsigned i = 0; i < 16 && n > 0 && n < (int)sizeof row - 6; ++i) {
            const int32_t v = th[16 + 16 * c + i];
            n += v == INT32_MIN ? snprintf(row + n, sizeof row - n, " -") : snprintf(row + n, sizeof row - n, " %d", v / 1000);
          }
          at = put(out, at, cap, row, sizeof row);
        }
        #undef DECI
      }
    }
  }
  if (&native_adreno_export_stats && (native_adreno_export_stats[0] || native_adreno_export_stats[1])) {
    char row[120];
    snprintf(row, sizeof row, "[export] pieces=%u refused=%u generation=%u bytes=%u | complete generation=%u bytes=%u", native_adreno_export_stats[0],
             native_adreno_export_stats[1], native_adreno_export_stats[2], native_adreno_export_stats[3], export_ready, export_ready_bytes);
    at = put(out, at, cap, row, sizeof row);
  }
  if (&native_bluetooth_stats && (native_bluetooth_stats[0] || native_bluetooth_stats[14])) {
    const volatile uint64_t *b=native_bluetooth_stats;char row[300];
    snprintf(row,sizeof row,"[bluetooth] state=%llu error=%lld phase=%llu baud=%llu tx=%llu rx=%llu irq=%llu timeout=%llu sleep=%llu smmu=%llu/%llu fsr=%llx fw=%llx qup=%llx votes=%llx soc=%llx rompatch=%llx power=%llx owners=%llx",
        b[0],(long long)b[1],b[14],b[2],b[3],b[4],b[5],b[6],b[7],b[8],b[9],b[10],b[11],b[12],b[13],b[18],b[19],b[20],b[21]);
    at=put(out,at,cap,row,sizeof row);
    snprintf(row,sizeof row,"[bluetooth uart] fault=%llx/%llx/%llx/%llx malformed=%llu unmatched=%llu dma=%llu/%llu errors=%llu/%llu loop=%llx/%llx",
        b[22],b[23],b[24],b[25],b[26],b[27],b[28],b[29],b[15],b[16],b[30],b[31]);
    at=put(out,at,cap,row,sizeof row);
    if(&native_bluetooth_files && &native_bluetooth_firmware_source) {
      snprintf(row,sizeof row,"[bluetooth fw] source=%u files %.200s",native_bluetooth_firmware_source,native_bluetooth_files);
      at=put(out,at,cap,row,sizeof row);
    }
    if(&qbt_transport_activity) {
      snprintf(row,sizeof row,"[bluetooth stack] power=%u state=%u connect=%u channel=%u",
          qbt_transport_activity[0],qbt_transport_activity[1],qbt_transport_activity[2],qbt_transport_activity[3]);
      at=put(out,at,cap,row,sizeof row);
    }
    if(&native_bluetooth_ibs) {
      const volatile uint64_t *w=native_bluetooth_ibs;
      snprintf(row,sizeof row,"[bluetooth ibs] wake_ind=%llu wake_ack=%llu sleep_ind=%llu reverts=%llu refused=%llu unarmed=%llu cancel_timeouts=%llu wakes=%llu",
          (unsigned long long)w[0],(unsigned long long)w[1],(unsigned long long)w[2],(unsigned long long)w[3],(unsigned long long)w[4],
          (unsigned long long)w[5],(unsigned long long)w[6],(unsigned long long)w[7]);
      at=put(out,at,cap,row,sizeof row);
    }
    if(&native_bluetooth_processes) {
      snprintf(row,sizeof row,"[bluetooth proc] bluetoothd=%u/%u BlueTool=%u/%u",
          native_bluetooth_processes[0],native_bluetooth_processes[1],native_bluetooth_processes[2],native_bluetooth_processes[3]);
      at=put(out,at,cap,row,sizeof row);
    }
    if(&native_bluetooth_boot_state && native_bluetooth_boot_state[0]) {
      volatile uint32_t *s=native_bluetooth_boot_state;
      snprintf(row,sizeof row,"[bluetooth boot] pins=%x/%x pre-tx-rx=%u status=%x m=%x s=%x tx=%x rx=%x fifo=%x rxlen=%u tlv=%x final=%x",
          s[0],s[2],s[1],s[3],s[4],s[5],s[6],s[7],s[8],s[9],s[10],s[11]);
      at=put(out,at,cap,row,sizeof row);
    }
    if(&native_bluetooth_boot_text_length && &native_bluetooth_boot_text && native_bluetooth_boot_text) {
      uint32_t length=__atomic_load_n(&native_bluetooth_boot_text_length,__ATOMIC_ACQUIRE);
      if(length>8192)length=8192;
      for(uint32_t offset=0;offset<length;offset+=200) {
        uint32_t n=length-offset;if(n>200)n=200;
        snprintf(row,sizeof row,"[bluetooth boot text] %.*s",(int)n,native_bluetooth_boot_text+offset);
        at=put(out,at,cap,row,sizeof row);
      }
    }
    if(&native_bluetooth_boot_tail_length && &native_bluetooth_boot_tail) {
      uint32_t total=__atomic_load_n(&native_bluetooth_boot_tail_length,__ATOMIC_ACQUIRE);
      uint32_t count=total<256?total:256;
      for(uint32_t offset=0;offset<count;offset+=32) {
        int used=snprintf(row,sizeof row,"[bluetooth boot tail] %u/%u ",total-count+offset,total);
        uint32_t n=count-offset;if(n>32)n=32;
        for(uint32_t i=0;i<n;i++)used+=snprintf(row+used,sizeof row-(size_t)used,"%02x",native_bluetooth_boot_tail[(total-count+offset+i)%256]);
        at=put(out,at,cap,row,sizeof row);
      }
    }
    if(&native_bluetooth_boot_rx_length && &native_bluetooth_boot_rx) {
      uint32_t length=__atomic_load_n(&native_bluetooth_boot_rx_length,__ATOMIC_ACQUIRE);
      if(length>512)length=512;
      for(uint32_t offset=0;offset<length;offset+=32) {
        int used=snprintf(row,sizeof row,"[bluetooth boot rx] %u/%u ",offset,length);
        uint32_t n=length-offset;if(n>32)n=32;
        for(uint32_t i=0;i<n;i++)used+=snprintf(row+used,sizeof row-(size_t)used,"%02x",native_bluetooth_boot_rx[offset+i]);
        at=put(out,at,cap,row,sizeof row);
      }
    }
  }
  // WiFi bring-up (WifiProbe.cpp): stage, GCC votes, PCIe0 GDSC, halted branches, WLAN_EN/SW_CTRL/PERST# pins, LTSSM, root port ID, link.
  if (&native_wifi_stats && native_wifi_stats[0]) {
    char row[400];
    snprintf(row, sizeof row, "[wifi] st=%d v8=%x v0=%x gdsc=%x off=%x gpio=%06x ltssm=%x id=%08x lnk=%08x phy=%x", (int)native_wifi_stats[0],
             native_wifi_stats[1], native_wifi_stats[2], native_wifi_stats[3], native_wifi_stats[4], native_wifi_stats[5], native_wifi_stats[6],
             native_wifi_stats[7], native_wifi_stats[8], native_wifi_stats[9]);
    if (native_wifi_stats[0] >= 10 || (int)native_wifi_stats[0] <= -10)
      snprintf(row + strlen(row), sizeof row - strlen(row), " pins=%06x pwr=%x pcs=%x dbg0=%x dbg1=%x ep=%08x ms=%u wlan=%08x perst=%08x clkreq=%08x rails=%x rsc=%08x tcs=%x/%x/%x/%x rsctest=%x/%x/%x", native_wifi_stats[10],
               native_wifi_stats[11], native_wifi_stats[12], native_wifi_stats[13], native_wifi_stats[14], native_wifi_stats[15], native_wifi_stats[16],
               native_wifi_stats[17], native_wifi_stats[18], native_wifi_stats[19], native_wifi_stats[20], native_wifi_stats[21], native_wifi_stats[22], native_wifi_stats[23], native_wifi_stats[24], native_wifi_stats[25],
               native_wifi_stats[26], native_wifi_stats[27], native_wifi_stats[28]);
    at = put(out, at, cap, row, sizeof row);
    if (&native_wifi_dump && native_wifi_stats[20])
      for (unsigned s = 0; s < 6; ++s) {
        char dump[200];
        int len = snprintf(dump, sizeof dump, "[wifi-tcs%u]", s);
        for (unsigned w = 0; w < 18; ++w) len += snprintf(dump + len, sizeof dump - (unsigned)len, " %x", native_wifi_dump[s * 18 + w]);
        at = put(out, at, cap, dump, sizeof dump);
      }
    if (&native_wifi_pmic && native_wifi_pmic[0]) {
      char row[260];
      snprintf(row, sizeof row, "[wifi-pmic] arb=%x apids=%u regs=%u/%u gpio3=%x before=%08x.%08x.%08x write=%x after=%08x.%08x.%08x", native_wifi_pmic[0],
               native_wifi_pmic[1], native_wifi_pmic[2] & 0xffff, native_wifi_pmic[2] >> 16, native_wifi_pmic[3], native_wifi_pmic[4], native_wifi_pmic[5], native_wifi_pmic[6],
               native_wifi_pmic[10], native_wifi_pmic[7], native_wifi_pmic[8], native_wifi_pmic[9]);
      at = put(out, at, cap, row, sizeof row);
      snprintf(row, sizeof row, "[wifi-rails] cmd-db addresses ldob15 smpg6 smpg4 smpe4 smpg5 smpg2: %x %x %x %x %x %x", native_wifi_pmic[11], native_wifi_pmic[12],
               native_wifi_pmic[13], native_wifi_pmic[14], native_wifi_pmic[15], native_wifi_pmic[16]);
      at = put(out, at, cap, row, sizeof row);
      snprintf(row, sizeof row, "[wifi-rails] enabled-by-pmic-read=%x looked-at=%x last-wait-ms=%u total-ms=%u", native_wifi_pmic[22] & 0xff, native_wifi_pmic[22] >> 8 & 0xff,
               native_wifi_pmic[22] >> 16, native_wifi_pmic[23]);
      at = put(out, at, cap, row, sizeof row);
      if (&native_wifi_ldo && (native_wifi_ldo[0] || native_wifi_ldo[12])) {
        snprintf(row, sizeof row, "[wifi-1v8] before: %08x/%08x %08x/%08x %08x/%08x %08x/%08x %08x/%08x %08x/%08x", native_wifi_ldo[0], native_wifi_ldo[1], native_wifi_ldo[2], native_wifi_ldo[3],
                 native_wifi_ldo[4], native_wifi_ldo[5], native_wifi_ldo[6], native_wifi_ldo[7], native_wifi_ldo[8], native_wifi_ldo[9], native_wifi_ldo[10], native_wifi_ldo[11]);
        at = put(out, at, cap, row, sizeof row);
        snprintf(row, sizeof row, "[wifi-1v8] after: %08x/%08x %08x/%08x %08x/%08x %08x/%08x %08x/%08x %08x/%08x", native_wifi_ldo[12], native_wifi_ldo[13], native_wifi_ldo[14], native_wifi_ldo[15],
                 native_wifi_ldo[16], native_wifi_ldo[17], native_wifi_ldo[18], native_wifi_ldo[19], native_wifi_ldo[20], native_wifi_ldo[21], native_wifi_ldo[22], native_wifi_ldo[23]);
        at = put(out, at, cap, row, sizeof row);
      }
      if (&native_wifi_cfg && (native_wifi_cfg[0] || native_wifi_cfg[8])) {
        snprintf(row, sizeof row, "[wifi-cfg] first(at %u): ep=%08x cmd=%08x bar0=%08x bar1=%08x lnk=%08x dbg0=%08x mem=%08x rcmd=%08x | end: ep=%08x cmd=%08x bar0=%08x bar1=%08x lnk=%08x dbg0=%08x mem=%08x rcmd=%08x restored=%u",
                 native_wifi_cfg[16], native_wifi_cfg[0], native_wifi_cfg[1], native_wifi_cfg[2], native_wifi_cfg[3], native_wifi_cfg[4], native_wifi_cfg[5], native_wifi_cfg[6], native_wifi_cfg[7],
                 native_wifi_cfg[8], native_wifi_cfg[9], native_wifi_cfg[10], native_wifi_cfg[11], native_wifi_cfg[12], native_wifi_cfg[13], native_wifi_cfg[14], native_wifi_cfg[15], native_wifi_cfg[17]);
        at = put(out, at, cap, row, sizeof row);
        snprintf(row, sizeof row, "[wifi-smmu] gfsr=%x gfsynr0=%x cb-fsr=%x far=%x.%x fsynr0=%x sctlr=%x tcr=%x ttbr0=%x cbar=%x", native_wifi_cfg[18], native_wifi_cfg[19], native_wifi_cfg[20], native_wifi_cfg[22], native_wifi_cfg[21], native_wifi_cfg[23], native_wifi_cfg[24], native_wifi_cfg[25], native_wifi_cfg[26], native_wifi_cfg[27]);
        at = put(out, at, cap, row, sizeof row);
        snprintf(row, sizeof row, "[wifi-img] sum32(first 512K)=%u after=%u first-word=%08x size=%u", native_wifi_cfg[28], native_wifi_cfg[30], native_wifi_cfg[29], native_wifi_cfg[31]);
        at = put(out, at, cap, row, sizeof row);
      }
      if (&native_wifi_ev) for (unsigned k = 0; k < 2; ++k) {
        volatile uint32_t *e = native_wifi_ev + 24 * k;
        if (!e[8] && !e[0] && !e[12] && !e[13] && !e[18]) continue;
        snprintf(row, sizeof row, "[wifi-ev%u] er0: %08x %08x %08x %08x | %08x %08x %08x %08x er1: %08x %08x %08x %08x ctx rp/wp: %x/%x %x/%x sink: %08x %08x bhie: addrlo=%x hi=%x size=%x db=%x status=%x", k,
                 e[0], e[1], e[2], e[3], e[4], e[5], e[6], e[7], e[8], e[9], e[10], e[11], e[12], e[13], e[14], e[15], e[16], e[17], e[18], e[19], e[20], e[22], e[23]);
        at = put(out, at, cap, row, sizeof row);
      }
      if (&native_wifi_chip && native_wifi_chip[0]) {
        snprintf(row, sizeof row, "[wifi-chip] ltssm=%x hotrst=%x cookie=%x warm=%x warm-after=%x cause=%x global-before=%x after=%x mhistatus=%x->%x ee=%x aspm-ctl=%x msi-ctl=%x",
                 native_wifi_chip[0], native_wifi_chip[1], native_wifi_chip[2], native_wifi_chip[3], native_wifi_chip[4], native_wifi_chip[5], native_wifi_chip[6], native_wifi_chip[7],
                 native_wifi_chip[8], native_wifi_chip[9], native_wifi_chip[10], native_wifi_chip[11], native_wifi_chip[12]);
        at = put(out, at, cap, row, sizeof row);
      }
      if (&native_wifi_pon && native_wifi_pon[0]) {
        snprintf(row, sizeof row, "[wifi-pon] ppid/owner=%x bytes08..27=%08x %08x %08x %08x %08x %08x %08x %08x sn7=%08x sid=%08x", native_wifi_pon[0], native_wifi_pon[1], native_wifi_pon[2],
                 native_wifi_pon[3], native_wifi_pon[4], native_wifi_pon[5], native_wifi_pon[6], native_wifi_pon[7], native_wifi_pon[8], native_wifi_pon[9], native_wifi_pon[10]);
        at = put(out, at, cap, row, sizeof row);
      }
      if (&native_wifi_ep && native_wifi_ep[0]) {
        snprintf(row, sizeof row, "[wifi-ep] st=%u bar0-mask=%08x bar0=%08x cmd=%08x rp-mem=%08x mhi: len=%x ver=%x cfg=%x bhioff=%x bhieoff=%x ctrl=%x status=%x bhi: ver=%x exec=%x st=%x err=%x",
                 native_wifi_ep[0], native_wifi_ep[1], native_wifi_ep[2], native_wifi_ep[3], native_wifi_ep[4], native_wifi_ep[5], native_wifi_ep[6], native_wifi_ep[7],
                 native_wifi_ep[8], native_wifi_ep[9], native_wifi_ep[10], native_wifi_ep[11], native_wifi_ep[12], native_wifi_ep[13], native_wifi_ep[14], native_wifi_ep[15]);
        at = put(out, at, cap, row, sizeof row);
      }
      if (&native_wifi_mhi && native_wifi_mhi[0]) {
        snprintf(row, sizeof row, "[wifi-mhi] step=%d smmu=%x part=%x amss=%u segs=%u boot=%x ee=%x state=%x bhi-status=%x bhi-err=%x dbg=%x.%x.%x mhistatus=%x ms=%u bhie=%x",
                 (int)native_wifi_mhi[0], native_wifi_mhi[1], native_wifi_mhi[2], native_wifi_mhi[3], native_wifi_mhi[4], native_wifi_mhi[5], native_wifi_mhi[6], native_wifi_mhi[7],
                 native_wifi_mhi[8], native_wifi_mhi[9], native_wifi_mhi[10], native_wifi_mhi[11], native_wifi_mhi[12], native_wifi_mhi[13], native_wifi_mhi[14], native_wifi_mhi[15]);
        at = put(out, at, cap, row, sizeof row);
        if (&native_wifi_mhi_ms) {
          snprintf(row, sizeof row, "[wifi-mhi-ms] smmu-substep=%u last-smmu-access=%x buffers=%u found=%u read=%u smmu=%u sbl=%u ctx=%u end=%u", native_wifi_mhi[12], native_wifi_mhi_ms[7], native_wifi_mhi_ms[0], native_wifi_mhi_ms[1],
                   native_wifi_mhi_ms[2], native_wifi_mhi_ms[3], native_wifi_mhi_ms[4], native_wifi_mhi_ms[5], native_wifi_mhi_ms[6]);
          at = put(out, at, cap, row, sizeof row);
        }
      }
      if (&native_wifi_text && native_wifi_text_n) {
        if (&nw_wifi_stats) {
          snprintf(row, sizeof row, "[wifi-nw] stage=%u scans=%u frames=%u beacons=%u networks=%u err=%d lines=%u", nw_wifi_stats.stage, nw_wifi_stats.scans, nw_wifi_stats.frames,
                   nw_wifi_stats.beacons, nw_wifi_stats.bss_seen, nw_wifi_stats.last_err, native_wifi_text_n);
          at = put(out, at, cap, row, sizeof row);
          if (&nw_wifi_where) {
            snprintf(row, sizeof row, "[wifi-where] kind=%llu fn=%llx depth=%llu ms=%llu", (unsigned long long)nw_wifi_where[0], (unsigned long long)nw_wifi_where[1],
                     (unsigned long long)nw_wifi_where[2], (unsigned long long)nw_wifi_where[3]);
            at = put(out, at, cap, row, sizeof row);
          }
          uint32_t f[10] = {0};
          if (&native_ufs_extra_fault && native_ufs_extra_fault(f)) {
            snprintf(row, sizeof row, "[wifi-smmu] gfsr=%08x cb-fsr=%08x far=%08x%08x fsynr0=%08x", f[0], f[2], f[4], f[3], f[5]);
            at = put(out, at, cap, row, sizeof row);
          }
        }
        // the lines added since the last slot, at most 100 per slot; the rest wait for the next one while the ring still holds them
        static uint32_t shown;
        const uint32_t n = native_wifi_text_n;
        uint32_t i = shown;
        if (n - i > sizeof native_wifi_text / sizeof native_wifi_text[0]) i = n - (uint32_t)(sizeof native_wifi_text / sizeof native_wifi_text[0]);
        for (uint32_t k = 0; i < n && k < 100; ++i, ++k) {
          char line[124];
          snprintf(line, sizeof line, "[wifi-log] %.110s", native_wifi_text[i % (sizeof native_wifi_text / sizeof native_wifi_text[0])]);
          at = put(out, at, cap, line, sizeof line);
        }
        shown = i;
        // the notices among them, which the debug lines cannot push out of their own ring: at most 40 new ones per slot
        if (&native_wifi_note) {
          static uint32_t noted;
          const uint32_t m = native_wifi_note_n;
          uint32_t j = noted;
          if (m - j > sizeof native_wifi_note / sizeof native_wifi_note[0]) j = m - (uint32_t)(sizeof native_wifi_note / sizeof native_wifi_note[0]);
          for (uint32_t k = 0; j < m && k < 40; ++j, ++k) {
            char line[124];
            snprintf(line, sizeof line, "[wifi-msg] %.110s", native_wifi_note[j % (sizeof native_wifi_note / sizeof native_wifi_note[0])]);
            at = put(out, at, cap, line, sizeof line);
          }
          noted = j;
        }
      }
      snprintf(row, sizeof row, "[wifi-pcie] pipe-halt=%08x perst=%08x dbg0@20ms=%x dbg1@20ms=%x pipe-mux=%x", native_wifi_pmic[17], native_wifi_pmic[18], native_wifi_pmic[19],
               native_wifi_pmic[21], native_wifi_pmic[20]);
      at = put(out, at, cap, row, sizeof row);
      // every candidate regulator peripheral that exists, before and after the votes; v is the 0x41 0x40 pair
      const unsigned nb = native_wifi_pmic[2] & 0xffff, na = native_wifi_pmic[2] >> 16;
      for (unsigned i = 0; i < nb && i < 112; ++i) {
        const uint32_t k0 = native_wifi_pmic[24 + 2 * i], v0 = native_wifi_pmic[25 + 2 * i];
        uint32_t v1 = v0;
        if (i < na && native_wifi_pmic[248 + 2 * i] == k0) v1 = native_wifi_pmic[249 + 2 * i];
        char line[120];
        snprintf(line, sizeof line, "[wifi-reg] ppid=%03x type=%x/%x before st=%02x en=%02x v=%02x%02x after st=%02x en=%02x", k0 >> 16, k0 >> 8 & 0xff, k0 & 0xff,
                 v0 >> 24, v0 >> 16 & 0xff, v0 & 0xff, v0 >> 8 & 0xff, v1 >> 24, v1 >> 16 & 0xff);
        at = put(out, at, cap, line, sizeof line);
      }
    }
  }
  // Display controller state (DisplayTimingProbe.cpp): per interface timing enable, config, counter enable, frame count then one second
  // later, line count, vsync period, status; then every pipe's size/address/stride/format and the CTLs.
  if (&native_dpu_stats && &native_dpu_pipes && native_dpu_stats[0]) {
    char row[200];
    const volatile uint32_t *d = native_dpu_stats, *p = native_dpu_pipes;
    snprintf(row, sizeof row, "[dpu] st=%d hw=%x us=%u i1 en=%x cfg=%x cnt=%x f=%u..%u ln=%u vp=%u s=%x i2 en=%x cfg=%x cnt=%x f=%u..%u ln=%u vp=%u s=%x",
             (int)d[0], d[1], d[18], d[2], d[3], d[4], d[5], d[6], d[7], d[8], d[9], d[10], d[11], d[12], d[13], d[14], d[15], d[16], d[17]);
    at = put(out, at, cap, row, sizeof row);
    for (int half = 0; half < 2; ++half) {
      int n = snprintf(row, sizeof row, "[dpu pipes%d]", half);
      for (int i = half * 5; i < half * 5 + 5 && n < (int)sizeof row; ++i)
        n += snprintf(row + n, sizeof row - n, " %x/%x/%x/%x", p[4 * i], p[4 * i + 1], p[4 * i + 2], p[4 * i + 3]);
      at = put(out, at, cap, row, sizeof row);
    }
    snprintf(row, sizeof row, "[dpu ctl] fb=%x%08x %x/%x/%x %x/%x/%x %x/%x/%x %x/%x/%x", p[41], p[40], p[42], p[43], p[44], p[45], p[46], p[47],
             p[48], p[49], p[50], p[51], p[52], p[53]);
    at = put(out, at, cap, row, sizeof row);
    // sheng-dpu=2 and 3 (DisplayTimingProbe.cpp native_dpu_more): VIG 0 and 1, CTL 0, the tear check of interfaces 1 and 2, the flush latch test.
    if (&native_dpu_more && (native_dpu_more[0] | native_dpu_more[20] | native_dpu_more[31])) {
      const volatile uint32_t *m = native_dpu_more;
      for (int k = 0; k < 2; ++k) {
        snprintf(row, sizeof row, "[dpu vig%d] xy=%x out=%x/%x src1=%x unpack=%x op=%x ubwc=%x fetch=%x sw=%x", k, m[10 * k], m[10 * k + 1],
                 m[10 * k + 2], m[10 * k + 3], m[10 * k + 4], m[10 * k + 5], m[10 * k + 6], m[10 * k + 7], m[10 * k + 8]);
        at = put(out, at, cap, row, sizeof row);
      }
      snprintf(row, sizeof row, "[dpu ctl0] top=%x start=%x fetch=%x intf flush=%x pipes=%x layers=%x master=%x | tear i1 %x/%x i2 %x/%x"
               " | flush test %x->%x %dus end %x frames %u..%u", m[20], m[21], m[22], m[23], m[24], m[25], m[26], m[27], m[28], m[29], m[30],
               m[31], m[32], (int)m[33], m[34], m[35], m[36]);
      at = put(out, at, cap, row, sizeof row);
    }
  }
  // The compositor's swapped surfaces (NativeLegacyDisplay.cpp): distinct, swaps, then per surface allocation KiB, physical segments, largest KiB.
  if (&native_legacy_surfaces && native_legacy_surfaces[0]) {
    char row[200];
    const volatile uint32_t *v = native_legacy_surfaces;
    snprintf(row, sizeof row, "[swap surfaces] %u seen, %u swaps | %uK %u segs max %uK | %uK %u segs max %uK | %uK %u segs max %uK | %uK %u segs max %uK",
             v[0], v[1], v[2] >> 10, v[3], v[4], v[5] >> 10, v[6], v[7], v[8] >> 10, v[9], v[10], v[11] >> 10, v[12], v[13]);
    at = put(out, at, cap, row, sizeof row);
  }
  // T48: the zero-copy probe (sheng-dpu-probe=1, NativeLegacyDisplay.cpp native_legacy_probe): what the display fetched at the flip,
  // the latch and when the surface left the screen, as 16 4-bit luminance points (hex digit i = grid point i, row-major from the top
  // left), with the GPU's submitted/completed fences. Then the kept flips, oldest first.
  if (&native_legacy_probe && (native_legacy_probe[0] || native_legacy_probe[8])) {
    char row[240];
    const volatile uint32_t *p = native_legacy_probe;
    snprintf(row, sizeof row, "[dpu probe] flips %u | changed flip->latch %u latch->leave %u on refresh %u | gpu busy at flip %u submitted before latch %u"
             " | reflipped unchanged %u | map fail %u | delayed %u gpu waits %u gave up %u max %uus",
             p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7], p[8], p[9], p[10], p[11]);
    at = put(out, at, cap, row, sizeof row);
    if (&native_legacy_probe_ring && &native_legacy_probe_next && native_legacy_probe_next) {
      const uint32_t total = native_legacy_probe_next, rows = total < 24 ? total : 24;
      for (uint32_t i = 0; i < rows; ++i) {
        const volatile uint32_t *w = native_legacy_probe_ring[(total - rows + i) % 24];
        snprintf(row, sizeof row, "[dpu probe %2u] slot %u flags %x ticks %u | fence sub %u done %u sub@latch %u | flip %08x%08x latch %08x%08x leave %08x%08x",
                 total - rows + i, w[0] & 0xff, (w[0] >> 8) & 0xff, w[0] >> 16, w[1], w[2], w[3], w[5], w[4], w[7], w[6], w[9], w[8]);
        at = put(out, at, cap, row, sizeof row);
      }
    }
  }
  // Frames as they reach the screen, by copy or by flip, and the time between them (NativeLegacyDisplay.cpp native_legacy_frames).
  if (&native_legacy_frames && (native_legacy_frames[0] || native_legacy_frames[1])) {
    char row[200];
    const volatile uint32_t *f = native_legacy_frames;
    snprintf(row, sizeof row, "[frames] copied %u flipped %u | gaps <=9ms %u <=17 %u <=25 %u <=34 %u <=50 %u longer %u | longest under 1 s %ums",
             f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7], f[8]);
    at = put(out, at, cap, row, sizeof row);
  }
  // T51: where each frame's time goes (NativeLegacyDisplay.cpp native_legacy_timeline), the GPU's own time per submission (GpuPowerProbe.cpp
  // native_gpu_time), what the GPU driver's per-submission cache maintenance cleans (NativeAdrenoVm.cpp native_adreno_maint) and the
  // timeouts clients ask fence waits for (NativeAdrenoUserClient.cpp native_adreno_wait_asked). Buckets: under 1, 2, 4, 8, 12, 17, 25, 50 ms, more.
  if (&native_legacy_timeline) {
    static const char *const kStage[3] = {"compositor", "to screen", "latch"};
    for (unsigned k = 0; k < 3; ++k) {
      const volatile uint32_t *t = native_legacy_timeline[k];
      uint32_t n = 0;
      for (unsigned b = 0; b < 9; ++b) n += t[b];
      if (!n) continue;
      char row[200];
      snprintf(row, sizeof row, "[frame time] %-10s n=%u total %ums mean %uus | <1 %u <2 %u <4 %u <8 %u <12 %u <17 %u <25 %u <50 %u more %u", kStage[k], n,
               t[9], (uint32_t)((uint64_t)t[9] * 1000 / n), t[0], t[1], t[2], t[3], t[4], t[5], t[6], t[7], t[8]);
      at = put(out, at, cap, row, sizeof row);
    }
  }
  if (&native_gpu_time && native_gpu_time[9]) {
    char row[240];
    const volatile uint32_t *g = native_gpu_time;
    snprintf(row, sizeof row, "[gpu time] n=%u total %ums mean %uus max %uus | <1 %u <2 %u <4 %u <8 %u <12 %u <17 %u <25 %u <50 %u more %u | idle %ums queued %ums batched %u untimed %u",
             g[9], g[10] / 1000, g[10] / g[9], g[11], g[0], g[1], g[2], g[3], g[4], g[5], g[6], g[7], g[8], g[12], g[13], g[14], g[15]);
    at = put(out, at, cap, row, sizeof row);
  }
  // T53: what the submissions asked of the GPU (the asteroids Turnip patch's counts) and where their GPU time went (GpuPowerProbe.cpp
  // native_gpu_work).
  if (&native_gpu_work && (native_gpu_work[0] || native_gpu_work[1] || native_gpu_work[2] || native_gpu_work[3] || native_gpu_work[4])) {
    char row[300];
    const volatile uint32_t *w = native_gpu_work;
    snprintf(row, sizeof row, "[gpu work] by passes: none %u/%ums 1 %u/%ums 2-3 %u/%ums 4-7 %u/%ums 8+ %u/%ums | passes %u sysmem %u blits %u area %uMP | with sysmem %u/%ums | most passes %u",
             w[0], w[5], w[1], w[6], w[2], w[7], w[3], w[8], w[4], w[9], w[10], w[11], w[12], w[14], w[15], w[16], w[17]);
    at = put(out, at, cap, row, sizeof row);
    if (&native_gpu_why) {
      const volatile uint32_t *y = native_gpu_why;
      snprintf(row, sizeof row, "[gpu sysmem why] submissions/GPU ms: debug %u/%u no-fit %u/%u empty %u/%u tess %u/%u feedback %u/%u tiles-no-binning %u/%u autotune %u/%u other %u/%u",
               y[0], y[8], y[1], y[9], y[2], y[10], y[3], y[11], y[4], y[12], y[5], y[13], y[6], y[14], y[7], y[15]);
      at = put(out, at, cap, row, sizeof row);
    }
  }
  // T55: GPU time per kind of work, from GPU timestamps around each render pass, blit, copy, resolve and image clear (the asteroids
  // Turnip patch turnip-asteroids-timing.patch, totals sent about once a second; NativeAdreno native_adreno_optime).
  if (&native_adreno_optime && native_adreno_optime[12]) {
    char row[300];
    const volatile uint32_t *o = native_adreno_optime;
    snprintf(row, sizeof row, "[gpu ops] n/ms: gmem passes %u/%u sysmem passes %u/%u blits %u/%u copies %u/%u resolves %u/%u clears %u/%u | cmd buffers %u, not run %u, dropped %u",
             o[6], o[0] / 1000, o[7], o[1] / 1000, o[8], o[2] / 1000, o[9], o[3] / 1000, o[10], o[4] / 1000, o[11], o[5] / 1000, o[12], o[13], o[14]);
    at = put(out, at, cap, row, sizeof row);
  }
  // T60: passes by size (large: 1 MP of render area or more): timed passes and GPU ms with mean area; the autotune's measured passes
  // with draws and samples passed per pass, and samples per pixel of render area (overdraw, in tenths).
  if (&native_adreno_fragstats && (native_adreno_fragstats[0] || native_adreno_fragstats[3])) {
    char row[400];
    const volatile uint32_t *f = native_adreno_fragstats;
    const unsigned ln = f[0] ? f[0] : 1, sn = f[3] ? f[3] : 1, la = f[6] ? f[6] : 1, sa = f[10] ? f[10] : 1;
    const unsigned lk = f[9] ? f[9] : 1, sk = f[13] ? f[13] : 1;
    snprintf(row, sizeof row, "[gpu frags] large passes %u %ums (%uus, %uK px each) small %u %ums (%uus, %uK px) | measured large %u: draws %u.%u samples %uK overdraw %u.%u (sysmem %u) small %u: draws %u.%u samples %uK overdraw %u.%u | most draws %u",
             f[0], f[1] / 1000, f[1] / ln, f[2] / ln, f[3], f[4] / 1000, f[4] / sn, f[5] / sn,
             f[6], f[7] / la, (f[7] * 10 / la) % 10, f[8] / la, f[8] / lk, (f[8] * 10 / lk) % 10, f[14],
             f[10], f[11] / sa, (f[11] * 10 / sa) % 10, f[12] / sa, f[12] / sk, (f[12] * 10 / sk) % 10, f[15]);
    at = put(out, at, cap, row, sizeof row);
  }
  // T59: GMEM passes by stage (asteroids-tu-time=tiles): begin with binning, the first subpass's loads and clears, draws and stores
  // summed over the tiles, the pass's end, and tile switches; tiles, tile size, render area, attachments loaded and stored per pass.
  if (&native_adreno_tiletime && native_adreno_tiletime[0]) {
    char row[360];
    const volatile uint32_t *t = native_adreno_tiletime;
    const unsigned n = t[0], tiles = t[7] ? t[7] : 1;
    snprintf(row, sizeof row, "[gpu tiles] gmem passes %u ms: begin+binning %u loads+clears %u draws %u stores %u end %u between tiles %u | tiles %u (%u.%u per pass, max %u) tile %uK px area %uK px per pass | hw binning %u | attachments per pass loaded %u.%u stored %u.%u | multi-subpass %u rejected %u",
             n, t[1] / 1000, t[2] / 1000, t[3] / 1000, t[4] / 1000, t[5] / 1000, t[6] / 1000, t[7], t[7] / n, (t[7] * 10 / n) % 10, t[14],
             t[9] / tiles, t[10] / n, t[8], t[11] / n, (t[11] * 10 / n) % 10, t[12] / n, (t[12] * 10 / n) % 10, t[15], t[13]);
    at = put(out, at, cap, row, sizeof row);
  }
  if (&native_adreno_maint && native_adreno_maint[5]) {
    char row[240];
    const volatile uint64_t *m = native_adreno_maint;
    snprintf(row, sizeof row, "[gpu maint] per-submission MiB: imports read %llu, imports written (skipped) %llu, write-combined %llu, cacheable owned %llu (%llu buffers, largest %lluK), imports invalidated %llu | calls %llu",
             (unsigned long long)(m[0] >> 20), (unsigned long long)(m[1] >> 20), (unsigned long long)(m[2] >> 20), (unsigned long long)(m[3] >> 20),
             (unsigned long long)m[7], (unsigned long long)(m[6] >> 10), (unsigned long long)(m[4] >> 20), (unsigned long long)m[5]);
    at = put(out, at, cap, row, sizeof row);
  }
  if (&native_adreno_wait_asked) {
    const volatile uint32_t *w = native_adreno_wait_asked;
    if (w[0] || w[1] || w[2] || w[3] || w[4]) {
      char row[160];
      snprintf(row, sizeof row, "[fence asked] timeouts clients ask for: none (poll) %u, <1ms %u, <10ms %u, <100ms %u, longer %u", w[0], w[1], w[2], w[3], w[4]);
      at = put(out, at, cap, row, sizeof row);
    }
  }
  // Direct scanout (sheng-dpu-scanout): the display bank's stage 1 (NativeUfs), then the flips (NativeLegacyDisplay.cpp native_legacy_direct).
  if (&native_ufs_dpu_state && native_ufs_dpu_state) {
    char row[600];
    const volatile uint32_t *c = native_ufs_dpu_check;
    int n = snprintf(row, sizeof row, "[direct scanout] bank %x ttbr0=%x tcr=%x fsr %x->%x far=%x%08x fsynr0=%x watched %uus now sctlr=%x fsr=%x",
                     native_ufs_dpu_state, c[0], c[1], c[2], c[3], c[5], c[4], c[6], c[7],
                     native_ufs_dpu_live ? native_ufs_dpu_live(0) : 0xdead, native_ufs_dpu_live ? native_ufs_dpu_live(1) : 0xdead);
    if (&native_legacy_direct) {
      const volatile uint32_t *d = native_legacy_direct;
      n += snprintf(row + n, sizeof row - (size_t)n, " | flips %u mapped %u mapfail %u latch>50ms %u max %uus mean %uus released %u copied %u to boot %u"
                    " | start %u waited %ums vig0 %x pipes %x",
                    d[0], d[1], d[2], d[3], d[4], d[0] ? d[5] / d[0] : 0, d[6], d[7], d[8], d[9], d[10], d[11], d[12]);
    }
    at = put(out, at, cap, row, sizeof row);
  }
  // ui-points: a picture of another size, resized by the display pipe (GopFramebuffer NativePanelScale.h). No row without the argument.
  {
    char row[300];
    if (boot_log_ui_size(row, sizeof row)) at = put(out, at, cap, row, sizeof row);
  }
  // ubwc-scanout: compressed frames fetched by the display itself (GopFramebuffer NativeScanUbwc.h). No row until it was switched on once.
  if (&native_scan_ubwc_stats && (native_scan_ubwc_stats[0] || native_scan_ubwc_setting)) {
    static const char *const why[9] = {"", "no safe load", "no mapping", "LOAD REFUSED", "decoder not known", "pipe not as at boot", "REGISTER NOT TAKEN", "DECODER ERRORS", "ANOTHER PICTURE"};
    char row[340];
    const volatile uint32_t *s = native_scan_ubwc_stats;
    snprintf(row, sizeof row, "[UBWC SCAN] %s%s set %x | frames %u switches %u | asked: shown %u later %u never %u | OLD PICTURE %u | errors %u last %x"
             " underruns %u | decoder %x was %x %x %x changed %u | no snapshot %u",
             (s[0] >> 16) == 0xdead ? "REFUSED: " : s[0] == 2 ? "on" : s[0] ? "ready" : "waiting", (s[0] >> 16) == 0xdead ? why[(s[0] & 15) % 9] : "",
             native_scan_ubwc_setting, s[5], s[6], s[7], s[8], s[9], s[10], s[11], s[12], s[14], s[1], s[2], s[3], s[4], s[13], s[15]);
    at = put(out, at, cap, row, sizeof row);
  }
  // picture-time: when each picture appeared, for iOS's frame timer (GopFramebuffer NativePictureTime.h). No row until it was switched on.
  if (&native_picture_time_stats && (native_picture_time_us || native_picture_time_stats[0])) {
    char row[200];
    const volatile uint32_t *s = native_picture_time_stats;
    snprintf(row, sizeof row, "[PICTURE TIME] set %u us | asked %u ended %u | reports %u, without a latch %u, NOT SENT %u last %x | age %u us",
             native_picture_time_us, s[0], s[1], s[2], s[3], s[4], s[5], s[6]);
    at = put(out, at, cap, row, sizeof row);
  }
  // T40i: the display bank's registers at the end of NativeUfs dpuEnable (fault or not), and the global fault registers.
  if (&native_ufs_dpu_dump && native_ufs_dpu_dump[18]) {
    char row[300];
    const volatile uint32_t *d = native_ufs_dpu_dump;
    snprintf(row, sizeof row, "[dpu dump] v%x sctlr=%x tcr2=%x ttbr0=%x%08x tcr=%x mair0=%x fsr=%x far=%x%08x fsynr0=%x fsynr1=%x cbar=%x cba2r=%x "
             "cbfrsynra=%x sgfsr=%x sgfsynr0=%x sgfsynr1=%x sgfar=%x contextidr=%x",
             d[18], d[0], d[1], d[3], d[2], d[4], d[5], d[6], d[8], d[7], d[9], d[10], d[11], d[12], d[13], d[14], d[15], d[16], d[17], d[19]);
    at = put(out, at, cap, row, sizeof row);
  }
  // The display streams in the apps SMMU as the boot loader left them (NativeUfs, sheng-dpu=2): per stream group|bank, SMR, S2CR, CBAR,
  // CBA2R, SCTLR, TTBR0, TCR, FSR.
  if (&native_ufs_dpu_smmu && native_ufs_dpu_smmu[0]) {
    char row[300];
    const volatile uint32_t *u = native_ufs_dpu_smmu;
    snprintf(row, sizeof row, "[dpu smmu] %x scr0=%x idr0=%x idr1=%x | 1c00 %x %x %x cbar=%x/%x sctlr=%x ttbr0=%x%08x tcr=%x fsr=%x"
             " | 1c02 %x %x %x cbar=%x/%x sctlr=%x ttbr0=%x%08x tcr=%x fsr=%x", u[0], u[1], u[2], u[3],
             u[4], u[5], u[6], u[7], u[8], u[9], u[11], u[10], u[12], u[22], u[13], u[14], u[15], u[16], u[17], u[18], u[20], u[19], u[21], u[23]);
    at = put(out, at, cap, row, sizeof row);
  }
  // Touch noise before the fuzz filter: resting or slow frames, mean step (x + y) and largest single-axis step, in 0.1 px.
  if (&native_touch_hold && native_touch_hold[7]) {
    char row[200];
    snprintf(row, sizeof row, "[touch hold] bridged=%u lifts none=%u far=%u weak=%u palm=%u taken=%u frames t2=%u t4=%u merges=%u peaks=%u full=%u ref=%u",
             native_touch_hold[0], native_touch_hold[1], native_touch_hold[2], native_touch_hold[3], native_touch_hold[4], native_touch_hold[5],
             native_touch_hold[6], native_touch_hold[7], native_touch_hold[10], native_touch_hold[11], native_touch_hold[12], native_touch_hold[13]);
    at = put(out, at, cap, row, sizeof row);
  }
  if (&native_touch_jitter && native_touch_jitter[0]) {
    char row[128];
    snprintf(row, sizeof row, "[touch jitter] frames=%u mean=%u max=%u smoothed mean=%u max=%u (0.1 px)", native_touch_jitter[0],
             native_touch_jitter[1] / native_touch_jitter[0], native_touch_jitter[2], &native_touch_hold ? native_touch_hold[8] / native_touch_jitter[0] : 0,
             &native_touch_hold ? native_touch_hold[9] : 0);
    at = put(out, at, cap, row, sizeof row);
  }
  // Distinct path lookups that failed for MobileSafari (S) and lsd (L): errno and path, in the order they first failed.
  if (&native_lookup_count && native_lookup_count) {
    char row[128];
    const unsigned n = native_lookup_count < 160 ? native_lookup_count : 160;
    snprintf(row, sizeof row, "[safari lookups] failed=%u", native_lookup_count);
    at = put(out, at, cap, row, sizeof row);
    for (unsigned i = 0; i < n; ++i) {
      snprintf(row, sizeof row, "SL%u %s", i, native_lookup_log[i]);
      at = put(out, at, cap, row, sizeof row);
    }
  }
  // Audio DSP bring-up (AdspProbe.cpp): stage and error, IPCC interrupts, the DSP's slave-kernel bits, SMEM items, AOSS mailbox, RSC id,
  // adsp.mbn KiB, ms to ready, GLINK messages in/out, channels up, opens nobody serves, last SCM result, rail votes; then its note.
  if (&native_adsp_stats && native_adsp_stats[0]) {
    char row[200];
    snprintf(row, sizeof row, "[adsp] st=%d err=%d irq=%d slave=%x items=%x qmp=%x rsc=%x fw=%dK rdy=%dms rx=%d tx=%d ch=%x unk=%d scm=%d/%x votes=%x",
             native_adsp_stats[0], native_adsp_stats[1], native_adsp_stats[2], native_adsp_stats[3], native_adsp_stats[4], native_adsp_stats[5],
             native_adsp_stats[6], native_adsp_stats[7], native_adsp_stats[8], native_adsp_stats[9], native_adsp_stats[10], native_adsp_stats[11],
             native_adsp_stats[12], native_adsp_stats[13], native_adsp_stats[14], native_adsp_stats[15]);
    at = put(out, at, cap, row, sizeof row);
    if (&native_adsp_text && native_adsp_text[0]) {
      snprintf(row, sizeof row, "[adsp] %.95s", native_adsp_text);
      at = put(out, at, cap, row, sizeof row);
    }
  }
  // IPC router link to the audio DSP and the service locator (ShengQrtr.c): stage (3 the DSP said hello), packets in, data in, bad, out,
  // refused, locator requests and answers, the DSP's node, its services, link ups/downs, unrouted data, last request name; then the
  // DSP's services as service:instance.
  if (&native_qrtr_stats && native_qrtr_stats[0]) {
    char row[200];
    snprintf(row, sizeof row, "[qrtr] st=%d in=%d data=%d bad=%d out=%d refused=%d loc=%d/%d node=%d svcs=%d up=%d down=%d unrouted=%d req=%x",
             native_qrtr_stats[0], native_qrtr_stats[1], native_qrtr_stats[2], native_qrtr_stats[3], native_qrtr_stats[4], native_qrtr_stats[5],
             native_qrtr_stats[6], native_qrtr_stats[7], native_qrtr_stats[8], native_qrtr_stats[9], native_qrtr_stats[10], native_qrtr_stats[11],
             native_qrtr_stats[12], native_qrtr_stats[13]);
    at = put(out, at, cap, row, sizeof row);
    if (&native_qrtr_text && native_qrtr_text[0]) {
      snprintf(row, sizeof row, "[qrtr] %.95s", native_qrtr_text);
      at = put(out, at, cap, row, sizeof row);
    }
  }
  // asteroids: the WiFi processor (WpssProbe.cpp, wifi=1 survey, 2 start): stage and error, doorbells, the WPSS's slave-kernel bits, SMEM
  // items, image KiB, ms to ready, GLINK messages in/out, IPCRTR state, last SCM x0, QRTR packets in, the WPSS's node, services, the WLFW
  // instance, WLAN SMP2P bits; then its note and the services it announced (service:instance, hex).
  // asteroids: the VPU (VideoProbe.cpp, video=N): its first 18 numbers and its text; the steps are in the messages.
  if (&native_video_stats && native_video_stats[0]) {
    char row[320];
    int n = scnprintf(row, sizeof row, "[video]");
    for (unsigned i = 0; i < 18; ++i) n += scnprintf(row + n, sizeof row - n, " %d", native_video_stats[i]);
    scnprintf(row + n, sizeof row - n, " %.127s", native_video_text);
    at = put(out, at, cap, row, sizeof row);
    // VideoToolbox over it (video=5): the transport's stage (2 published), opens, messages, refused | sessions, frames in, out, dropped,
    // errors, the last error's stage/value, unknown messages and the last one's type; the decoder device's counts; the host's last lines.
    if (&vt_paravirt_stage && vt_paravirt_stage) {
      scnprintf(row, sizeof row, "[video vt] %u %u %u %u | %u %u %u %u %u %u/%d %u %x", vt_paravirt_stage, vt_paravirt_opens, vt_paravirt_messages,
                vt_paravirt_refused, vt_host_sessions, vt_host_frames_in, vt_host_frames_out, vt_host_frames_dropped, vt_host_errors,
                vt_host_error_stage, vt_host_error_value, vt_host_unknown, vt_host_last_unknown);
      at = put(out, at, cap, row, sizeof row);
      n = scnprintf(row, sizeof row, "[video media]");
      for (unsigned i = 0; i < 14; ++i) n += scnprintf(row + n, sizeof row - n, " %x", iris_media_stats[i]);
      at = put(out, at, cap, row, sizeof row);
      const uint32_t lines = vt_host_trace_count;
      for (uint32_t i = lines > 8 ? lines - 8 : 0; i < lines; ++i) {
        scnprintf(row, sizeof row, "[video vt log] %u %.110s", i, vt_host_trace[i % 8]);
        for (char *c = row; *c; ++c) if (*c == '\n') *c = ' ';
        at = put(out, at, cap, row, sizeof row);
      }
    }
  }
  if (&native_wpss_stats && native_wpss_stats[0]) {
    char row[200];
    snprintf(row, sizeof row, "[wpss] st=%d err=%d irq=%d slave=%x items=%x fw=%dK rdy=%dms rx=%d tx=%d ch=%x scm=%d qrtr=%d node=%d svcs=%d wlfw=%x wlan=%x",
             native_wpss_stats[0], native_wpss_stats[1], native_wpss_stats[2], native_wpss_stats[3], native_wpss_stats[4], native_wpss_stats[5],
             native_wpss_stats[6], native_wpss_stats[7], native_wpss_stats[8], native_wpss_stats[9], native_wpss_stats[10], native_wpss_stats[11],
             native_wpss_stats[12], native_wpss_stats[13], native_wpss_stats[14], native_wpss_stats[15]);
    at = put(out, at, cap, row, sizeof row);
    if (&native_wpss_text && native_wpss_text[0]) {
      snprintf(row, sizeof row, "[wpss] %.95s", native_wpss_text);
      at = put(out, at, cap, row, sizeof row);
    }
    if (&native_wpss_crash && native_wpss_crash[0]) {
      char crash[248];
      snprintf(crash, sizeof crash, "[wpss] crash %.223s", native_wpss_crash);
      at = put(out, at, cap, crash, sizeof crash);
    }
    if (&native_wpss_wlen && native_wpss_wlen[2]) {
      snprintf(row, sizeof row, "[wpss] wl_en gpio44 cfg/io before %08x after %08x driven=%u", native_wpss_wlen[0], native_wpss_wlen[1],
               native_wpss_wlen[2] & 0xff);
      at = put(out, at, cap, row, sizeof row);
    }
    if (&native_wpss_files && native_wpss_files[0]) {
      char files[280];
      snprintf(files, sizeof files, "[wpss] files %.255s", native_wpss_files);
      at = put(out, at, cap, files, sizeof files);
    }
    if (&native_wpss_services && native_wpss_services[0]) {
      snprintf(row, sizeof row, "[wpss] svc %.159s", native_wpss_services);
      at = put(out, at, cap, row, sizeof row);
    }
  }
  // asteroids: the cameras (CameraHw.c, camera=N): step and error, chips and IDs, pins, the receiver, and a small picture (scripts/camera-picture.py).
  if (&asteroids_camera_row) {
    char row[512];
    for (unsigned i = 0; i < 40 && asteroids_camera_row(i, row, sizeof row) > 0; ++i) at = put(out, at, cap, row, sizeof row);
    for (unsigned i = 0; i < 64 && asteroids_camera_line(row, sizeof row) > 0; ++i) at = put(out, at, cap, row, sizeof row);
  }
  // asteroids: the first start of the camera's image processor (IcpProbe.cpp, icp=N).
  if (&asteroids_icp_row) {
    char row[512];
    for (unsigned i = 0; i < 7 && asteroids_icp_row(i, row, sizeof row) > 0; ++i) at = put(out, at, cap, row, sizeof row);
  }
  // asteroids: the WiFi module on the WPSS (AsteroidsWifi.cpp, wifi=5): stage and error, interrupts and vectors seen, QRTR packets in/out,
  // DMA KiB used/peak, firmware files served|refused<<16, SMMU result, dropped packets, scans asked, networks, rounds/1024, start result,
  // DMA failures; the module's own stage counters; the networks of the self-test scan; then the module's log lines since the last slot.
  if (&native_wlan_stats && native_wlan_stats[0]) {
    char row[240];
    snprintf(row, sizeof row, "[wlan] st=%d err=%d irq=%d vec=%x rx=%d tx=%d dma=%dK/%dK fw=%x smmu=%x drop=%d scans=%d nets=%d rounds=%d start=%d dmafail=%d",
             native_wlan_stats[0], native_wlan_stats[1], native_wlan_stats[2], native_wlan_stats[3], native_wlan_stats[4], native_wlan_stats[5],
             native_wlan_stats[6], native_wlan_stats[7], native_wlan_stats[8], native_wlan_stats[9], native_wlan_stats[10], native_wlan_stats[11],
             native_wlan_stats[12], native_wlan_stats[13], native_wlan_stats[14], native_wlan_stats[15]);
    at = put(out, at, cap, row, sizeof row);
    // the module's dispatcher (kind 1 irq, 2 timer, 3 work, 4 poll, 5 tasklet, 0 idle; fn relative to lx_now_ms) and its innermost wait (a mutex: no file,
    // line = the caller relative to lx_now_ms)
    if (&nw_wifi_where && &nw_wifi_wait) {
      const char *file = (const char *)(uintptr_t)nw_wifi_wait[0];
      snprintf(row, sizeof row, "[wlan-where] kind=%llu fn=%llx depth=%llu ms=%llu | wait %s:%llx since %llu", (unsigned long long)nw_wifi_where[0],
               (unsigned long long)nw_wifi_where[1], (unsigned long long)nw_wifi_where[2], (unsigned long long)nw_wifi_where[3], file ? file : "mutex",
               (unsigned long long)nw_wifi_wait[1], (unsigned long long)nw_wifi_wait[2]);
      at = put(out, at, cap, row, sizeof row);
    }
    if (&nw_wifi_stats) {
      snprintf(row, sizeof row, "[wlan-nw] stage=%u scans=%u frames=%u beacons=%u networks=%u err=%d", nw_wifi_stats.stage, nw_wifi_stats.scans,
               nw_wifi_stats.frames, nw_wifi_stats.beacons, nw_wifi_stats.bss_seen, nw_wifi_stats.last_err);
      at = put(out, at, cap, row, sizeof row);
    }
    if (&native_wlan_bss && native_wlan_bss[0]) {
      snprintf(row, sizeof row, "[wlan] nets %.223s", native_wlan_bss);
      at = put(out, at, cap, row, sizeof row);
    }
    // The lines added since the last slot, at most 100 per slot (the window keeps the newest slots: read the log within some minutes).
    if (&native_wlan_lines && native_wlan_lines) {
      static uint32_t shown;
      const uint32_t n = native_wlan_lines_n;
      uint32_t i = shown;
      if (n - i > 256) i = n - 256;
      for (uint32_t k = 0; i < n && k < 100; ++i, ++k) {
        char line[124];
        snprintf(line, sizeof line, "[wlan-log] %.110s", native_wlan_lines + (i % 256) * 112);
        at = put(out, at, cap, line, sizeof line);
      }
      shown = i;
    }
  }
  // Battery power source (ShengBattery.cpp): stage, percent, mV, mA, temperature (raw), flags (present, external, charging, full,
  // notifications on), refresh cycles, answers, timeouts|errors<<16, notifications, USB type, full/design mAh, cycles, dropped|ignored<<16,
  // send refusals.
  if (&native_battery_stats && native_battery_stats[0]) {
    char row[200];
    snprintf(row, sizeof row, "[battery] st=%d pct=%d mv=%d ma=%d temp=%d fl=%x cyc=%d ans=%d to=%x ntf=%d usb=%d full=%d design=%d cycles=%d drop=%x refuse=%d",
             native_battery_stats[0], native_battery_stats[1], native_battery_stats[2], native_battery_stats[3], native_battery_stats[4],
             native_battery_stats[5], native_battery_stats[6], native_battery_stats[7], native_battery_stats[8], native_battery_stats[9],
             native_battery_stats[10], native_battery_stats[11], native_battery_stats[12], native_battery_stats[13], native_battery_stats[14],
             native_battery_stats[15]);
    at = put(out, at, cap, row, sizeof row);
    // the raw readings (ShengBattery.cpp native_battery_raw): capacity property, both fuel gauges, temperature, current, valid bits,
    // the field the last timeout skipped
    if (&native_battery_raw) {
      snprintf(row, sizeof row, "[battery-raw] cap=%d g1=%d/%d g2=%d/%d temp=%d cur=%d valid=%x lastto=%d",
               native_battery_raw[0], native_battery_raw[1], native_battery_raw[2], native_battery_raw[3], native_battery_raw[4],
               native_battery_raw[5], native_battery_raw[6], native_battery_raw[7], native_battery_raw[8]);
      at = put(out, at, cap, row, sizeof row);
    }
    // the charger (ShengBattery.cpp native_charger_stats): USB online, type, adapter type, the board's adapter type, input limit and port
    // maximum (mA), USB mV and mA, battery status, charge type, thermal level, charge current (mA), adapter watts, authentication and
    // suspend bits, limit sets|tries<<8|port<<16, last limit result
    if (&native_charger_stats) {
      snprintf(row, sizeof row, "[charger] on=%d type=%d adap=%d real=%d icl=%d max=%d mv=%d ma=%d st=%d ct=%d lvl=%d fcc=%d w=%d auth=%x lim=%x res=%d",
               native_charger_stats[0], native_charger_stats[1], native_charger_stats[2], native_charger_stats[3], native_charger_stats[4],
               native_charger_stats[5], native_charger_stats[6], native_charger_stats[7], native_charger_stats[8], native_charger_stats[9],
               native_charger_stats[10], native_charger_stats[11], native_charger_stats[12], native_charger_stats[13], native_charger_stats[14],
               native_charger_stats[15]);
      at = put(out, at, cap, row, sizeof row);
    }
  }
  // Speaker playback (AudioProbe.cpp): stage (70 done; negative: the failing step), last DSP status, DSP answers, buffer map handle,
  // buffers sent and returned, amplifiers identified / PLL locked / reporting errors (bit per amplifier), SMMU result, the two I2C engines,
  // last opcode, I2C failures, DFS level 0 kHz, ms to playing; then per amplifier: device id, revision, EINT1, EINT2.
  if (&native_audio_stats && native_audio_stats[0]) {
    char row[240];
    snprintf(row, sizeof row, "[audio] st=%d status=%d ans=%d map=%x sent=%d done=%d amps=%x lock=%x err=%x smmu=%x bus=%x/%x op=%x i2cfail=%d starts=%x serve=%dms",
             native_audio_stats[0], native_audio_stats[1], native_audio_stats[2], native_audio_stats[3], native_audio_stats[4], native_audio_stats[5],
             native_audio_stats[6], native_audio_stats[7], native_audio_stats[8], native_audio_stats[9], native_audio_stats[10], native_audio_stats[11],
             native_audio_stats[12], native_audio_stats[13], native_audio_stats[14], native_audio_stats[15]);
    at = put(out, at, cap, row, sizeof row);
    if (&native_audio_amps) {
      snprintf(row, sizeof row, "[amps] %x/%x/%x/%x %x/%x/%x/%x %x/%x/%x/%x %x/%x/%x/%x %x/%x/%x/%x %x/%x/%x/%x",
               native_audio_amps[0][0], native_audio_amps[0][1], native_audio_amps[0][2], native_audio_amps[0][3],
               native_audio_amps[1][0], native_audio_amps[1][1], native_audio_amps[1][2], native_audio_amps[1][3],
               native_audio_amps[2][0], native_audio_amps[2][1], native_audio_amps[2][2], native_audio_amps[2][3],
               native_audio_amps[3][0], native_audio_amps[3][1], native_audio_amps[3][2], native_audio_amps[3][3],
               native_audio_amps[4][0], native_audio_amps[4][1], native_audio_amps[4][2], native_audio_amps[4][3],
               native_audio_amps[5][0], native_audio_amps[5][1], native_audio_amps[5][2], native_audio_amps[5][3]);
      at = put(out, at, cap, row, sizeof row);
    }
    // The audio channel's GLINK sends (AdspProbe.cpp noteChannel): sent, deferred, refused, queued, intent asked, remote intents, the
    // largest remote intent, the last deferred length.
    if (&native_adsp_audio) {
      snprintf(row, sizeof row, "[audio-glink] sent=%d deferred=%d refused=%d queued=%d asked=%d intents=%d largest=%d lastlen=%d",
               native_adsp_audio[0], native_adsp_audio[1], native_adsp_audio[2], native_adsp_audio[3], native_adsp_audio[4],
               native_adsp_audio[5], native_adsp_audio[6], native_adsp_audio[7]);
      at = put(out, at, cap, row, sizeof row);
    }
    // Every distinct property access of the audio server, in order: selector, object, scope letter, g/s (get/set), upper case if it failed.
    if (&sheng_audio_diag && sheng_audio_diag()) {
      const ShengAudioTrace *tr = (const ShengAudioTrace *)((const uint8_t *)sheng_audio_diag() - SHENG_AUDIO_DIAG_OFFSET + SHENG_AUDIO_TRACE_OFFSET);
      const unsigned total = tr->count < SHENG_AUDIO_TRACE_SLOTS ? tr->count : SHENG_AUDIO_TRACE_SLOTS;
      for (unsigned first = 0; first < total; first += 20) {
        int n = snprintf(row, sizeof row, "[audio-trace %u/%u]", first, total);
        for (unsigned i = first; i < total && i < first + 20 && n > 0 && n < (int)sizeof row - 12; ++i) {
          const uint32_t s = tr->entry[i][0], w = tr->entry[i][1];
          // Kind 8: a throw in the audio server's routing layer at offset s; kind 4: a failing call of that layer.
          if (w & 8) {n += snprintf(row + n, sizeof row - (size_t)n, " throw@%x", s); continue;}
          const char kind = (char)((w & 4) ? 'V' : (w & 1) ? ((w & 2) ? 'S' : 's') : ((w & 2) ? 'G' : 'g'));
          n += snprintf(row + n, sizeof row - (size_t)n, " %c%c%c%c%u%c%c", (char)(s >> 24), (char)(s >> 16), (char)(s >> 8), (char)s, w >> 24,
                        (char)((w >> 16) & 0xff), kind);
        }
        at = put(out, at, cap, row, sizeof row);
      }
    }
    // What the plug-in could not answer: loads of the plug-in, then up to 16 'selector'@object/scope entries.
    if (&sheng_audio_diag && sheng_audio_diag()) {
      const ShengAudioDiag *d = sheng_audio_diag();
      int n = snprintf(row, sizeof row, "[audio-props] loads=%u vol=%u sets=%u mix=%u inmiss=%u unknown=%u", d->loads, d->volume_milli, d->volume_sets,
                       d->mix_peak, d->in_misses, d->count);
      for (unsigned i = 0; i < d->count && i < 16 && n > 0 && n < (int)sizeof row - 16; ++i) {
        const uint32_t s = d->selector[i], w = d->where[i];
        n += snprintf(row + n, sizeof row - (size_t)n, " %c%c%c%c@%u%c", (char)(s >> 24), (char)(s >> 16), (char)(s >> 8), (char)s, w >> 24,
                      (char)(w & 0xff));
      }
      at = put(out, at, cap, row, sizeof row);
    }
    // The output volume (hal/ShengAudioPlugIn.c): the control's element, the volume in thousandths of a dB, how often iOS set it and the mute;
    // the last changes (ms since boot:thousandths of a dB, or mute / unmute); the last stretches of playback: start+length in ms (-1 still
    // playing), the peak iOS delivered > the peak after the volume, at which volume.
    if (&sheng_audio_diag && sheng_audio_diag()) {
      const uint8_t *page = (const uint8_t *)sheng_audio_diag() - SHENG_AUDIO_DIAG_OFFSET;
      const ShengAudioVolume *v = (const ShengAudioVolume *)(page + SHENG_AUDIO_VOLUME_OFFSET);
      const uint32_t events = v->events, plays = v->plays;
      snprintf(row, sizeof row, "[audio-volume] element=%u mdb=%d sets=%u mute=%u mutesets=%u changes=%u plays=%u", v->element, v->millidb,
               sheng_audio_diag()->volume_sets, v->muted, v->mute_sets, events, plays);
      at = put(out, at, cap, row, sizeof row);
      for (uint32_t i = events > SHENG_AUDIO_VOLUME_EVENTS ? events - SHENG_AUDIO_VOLUME_EVENTS : 0; i < events;) {
        int n = snprintf(row, sizeof row, "[audio-set]");
        for (unsigned k = 0; k < 10 && i < events; ++k, ++i) {
          const uint32_t ms = v->event[i % SHENG_AUDIO_VOLUME_EVENTS].ms;
          const int32_t value = v->event[i % SHENG_AUDIO_VOLUME_EVENTS].value;
          if (n <= 0 || n >= (int)sizeof row - 24) continue;
          if (value > 0) n += snprintf(row + n, sizeof row - (size_t)n, " %u:%s", ms, value == SHENG_AUDIO_VOLUME_MUTED ? "mute" : "unmute");
          else n += snprintf(row + n, sizeof row - (size_t)n, " %u:%d", ms, value);
        }
        at = put(out, at, cap, row, sizeof row);
      }
      for (uint32_t i = plays > SHENG_AUDIO_VOLUME_PLAYS ? plays - SHENG_AUDIO_VOLUME_PLAYS : 0; i < plays;) {
        int n = snprintf(row, sizeof row, "[audio-play]");
        for (unsigned k = 0; k < 4 && i < plays; ++k, ++i) {
          const uint32_t s = i % SHENG_AUDIO_VOLUME_PLAYS, start = v->play[s].start_ms, end = v->play[s].end_ms;
          if (n <= 0 || n >= (int)sizeof row - 52) continue;
          n += snprintf(row + n, sizeof row - (size_t)n, " %u+%d:%u>%u@%d", start, end ? (int)(end - start) : -1, v->play[s].peak_mix,
                        v->play[s].peak_out, v->play[s].millidb);
        }
        at = put(out, at, cap, row, sizeof row);
      }
    }
    // The audio service (ShengAudioService.cpp): state, opens, closes, requests, refused requests, memory maps, the lock sound press, the
    // playback / capture peak, playback periods taken before the plug-in had written them, and the plug-in's write position (frames).
    if (&native_audio_service && native_audio_service[0]) {
      const ShengAudioControl *ac = &sheng_audio_diag && sheng_audio_diag() ?
          (const ShengAudioControl *)((const uint8_t *)sheng_audio_diag() - SHENG_AUDIO_DIAG_OFFSET) : NULL;
      snprintf(row, sizeof row, "[audio-service] st=%d opens=%d closes=%d requests=%d refused=%d maps=%d press=%d peak=%d/%d late=%u holes=%u written=%llu",
               native_audio_service[0], native_audio_service[1], native_audio_service[2], native_audio_service[3], native_audio_service[4],
               native_audio_service[5], native_audio_service[6], native_audio_service[7] & 0xffff, (native_audio_service[7] >> 16) & 0xffff,
               ac ? ac->out_late : 0, ac ? ac->out_holes : 0, ac ? (unsigned long long)ac->out_written : 0ull);
      at = put(out, at, cap, row, sizeof row);
    }
    // Where the audio server writes and reads relative to the play position (frames): write-ahead least..most, read-behind least..most,
    // frames of the last write, writes.
    if (&sheng_audio_diag && sheng_audio_diag()) {
      const ShengAudioDiag *d = sheng_audio_diag();
      snprintf(row, sizeof row, "[audio-io] ahead=%d..%d behind=%d..%d frames=%u writes=%u overlap=%u/%u total=%u gaps=%u/%u int=%u/%u/%u/%u/%u/%u skew=%d..%d",
               d->ahead_min, d->ahead_max, d->behind_min, d->behind_max, d->io_frames, d->writes, d->overlaps, d->overlap_max,
               d->frames_total, d->gaps, d->gap_frames, d->interval[0], d->interval[1], d->interval[2], d->interval[3], d->interval[4],
               d->interval[5], d->skew_min, d->skew_max);
      at = put(out, at, cap, row, sizeof row);
      snprintf(row, sizeof row, "[audio-thread] pri=%d base=%d min=%d policy=%d tc=%d period=%u comp=%u constraint=%u clock=%u/%d", d->io_pri,
               d->io_base, d->io_pri_min, d->io_policy, d->io_tc, d->io_period, d->io_computation, d->io_constraint, d->host_clock,
               d->host_clock_result);
      at = put(out, at, cap, row, sizeof row);
      if (&native_audio_clock) {
        snprintf(row, sizeof row, "[audio-clock] step=%llu va=%llx pa=%llx value=%llx", native_audio_clock[0], native_audio_clock[1],
                 native_audio_clock[2], native_audio_clock[3]);
        at = put(out, at, cap, row, sizeof row);
      }
    }
    // The plug-in's last requests (AudioProbe.cpp sheng_audio_request): ms since boot and selector (0/1 output start/stop, 2/3 input).
    if (&native_audio_requests && native_audio_requests[16]) {
      int n = snprintf(row, sizeof row, "[audio-requests]");
      const uint64_t next = native_audio_requests[16], first = next > 16 ? next - 16 : 0;
      for (uint64_t i = first; i < next && n < (int)sizeof row - 16; ++i) {
        const uint64_t e = native_audio_requests[i % 16];
        n += snprintf(row + n, sizeof row - n, " %llu:%llu", e >> 4, e & 15);
      }
      at = put(out, at, cap, row, sizeof row);
    }
    // Playback and capture against the shared timeline (AudioProbe.cpp syncPlayback / syncCapture).
    if (&native_audio_sync) {
      snprintf(row, sizeof row, "[audio-sync] play resync=%d drift=%d..%d lead=%d capture resync=%d short=%d passed=%d", native_audio_sync[0],
               native_audio_sync[1], native_audio_sync[2], native_audio_sync[4], native_audio_sync[3] & 0xffff,
               (native_audio_sync[3] >> 16) & 0xffff, &native_audio_passed ? native_audio_passed : -1);
      at = put(out, at, cap, row, sizeof row);
    }
    if (&native_audio_pa) {
      snprintf(row, sizeof row, "[audio-buffer] pa=%llx", (unsigned long long)native_audio_pa);
      at = put(out, at, cap, row, sizeof row);
    }
  }
  // The microphone path (AudioProbe.cpp micBringUp): stage, PRM status, rail, TX SoundWire version, link, device status, device id,
  // codec efuse, codec SCP id, TX/VA MCLK control, interrupt status, component parameters, read timeouts, ms.
  if (&native_mic_stats && native_mic_stats[0]) {
    char row[220];
    snprintf(row, sizeof row, "[mic] st=%d prm=%x rail=%d swr=%x link=%x slaves=%x id=%x/%x efuse=%x scp=%x txclk=%x vaclk=%x irq=%x params=%x rdto=%d ms=%d",
             native_mic_stats[0], native_mic_stats[1], native_mic_stats[2], native_mic_stats[3], native_mic_stats[4], native_mic_stats[5],
             native_mic_stats[6], native_mic_stats[7], native_mic_stats[8], native_mic_stats[9], native_mic_stats[10], native_mic_stats[11],
             native_mic_stats[12], native_mic_stats[13], native_mic_stats[14], native_mic_stats[15]);
    at = put(out, at, cap, row, sizeof row);
    // T42: the codec reset pin read back, LDO B7/B8 from the PMIC (asteroids-mic-pmic=1), the master's COMP_STATUS at 1 ms, 100 ms, 1 s.
    if (&native_mic_extra) {
      snprintf(row, sizeof row, "[mic extra] reset=%x ldo7=%x/%x ldo8=%x/%x comp 1ms=%x 100ms=%x end=%x", native_mic_extra[0],
               native_mic_extra[1], native_mic_extra[2], native_mic_extra[3], native_mic_extra[4], native_mic_extra[5], native_mic_extra[6],
               native_mic_extra[7]);
      at = put(out, at, cap, row, sizeof row);
    }
    if (&native_mic_capture && native_mic_capture[0]) {
      snprintf(row, sizeof row, "[mic capture] st=%d status=%d asked=%d back=%d bytes=%d peak=%d mean=%d nonzero=%d", native_mic_capture[0],
               native_mic_capture[1], native_mic_capture[2], native_mic_capture[3], native_mic_capture[4], native_mic_capture[5],
               native_mic_capture[6], native_mic_capture[7]);
      at = put(out, at, cap, row, sizeof row);
      if (&native_mic_peaks && &native_mic_capture_s && native_mic_capture_s) {
        int n = snprintf(row, sizeof row, "[mic peaks] from %ums, per second:", &native_mic_capture_at ? native_mic_capture_at : 0);
        for (uint32_t k = 0; k < native_mic_capture_s && k < 30 && n > 0 && n < (int)sizeof row - 8; ++k) n += snprintf(row + n, sizeof row - (size_t)n, " %d", native_mic_peaks[k]);
        at = put(out, at, cap, row, sizeof row);
      }
    }
    if (&native_mic_regs) {
      snprintf(row, sizeof row, "[mic regs] tx %x %x %x %x va %x %x %x swr %x %x %x %x %x %x %x pin %x slew %x", native_mic_regs[0], native_mic_regs[1],
               native_mic_regs[2], native_mic_regs[3], native_mic_regs[4], native_mic_regs[5], native_mic_regs[6], native_mic_regs[7], native_mic_regs[8],
               native_mic_regs[9], native_mic_regs[10], native_mic_regs[11], native_mic_regs[12], native_mic_regs[13], native_mic_regs[14], native_mic_regs[15]);
      at = put(out, at, cap, row, sizeof row);
    }
    if (&native_mic_port && native_mic_port[0] | native_mic_port[1]) {
      snprintf(row, sizeof row, "[mic port] dec %x tx %x codec %x %x master %x %x %x path %x", native_mic_port[0], native_mic_port[1],
               native_mic_port[2], native_mic_port[3], native_mic_port[4], native_mic_port[5], native_mic_port[6], native_mic_port[7]);
      at = put(out, at, cap, row, sizeof row);
    }
    if (&native_mic_codec && &native_mic_port && native_mic_port[0]) {
      snprintf(row, sizeof row, "[mic codec] seq/stat/act/req %x usage/micb/sys/mux %x gain/ch2/txclk/amic %x txfe/wd/mbsel/pullup %x",
               native_mic_codec[0], native_mic_codec[1], native_mic_codec[2], native_mic_codec[3]);
      at = put(out, at, cap, row, sizeof row);
    }
    if (&native_mic_page && &native_mic_port && native_mic_port[0]) {
      snprintf(row, sizeof row, "[mic page] back/wrote %x fifo %x irq %x ver/gain/id0/fail %x", native_mic_page[0], native_mic_page[1],
               native_mic_page[2], native_mic_page[3]);
      at = put(out, at, cap, row, sizeof row);
    }
  }
  // Touch strokes in panel pixels as the digitizer published them (y mirrored, 0 = the edge the UI calls top): where each finger came
  // down and lifted, how long and over how many frames, and the extent of every contact so far (edge gestures need the outer pixels).
  if (&native_touch_stroke_count && &native_touch_strokes && &native_touch_extent && native_touch_stroke_count) {
    char row[160];
    const uint32_t n = native_touch_stroke_count;
    snprintf(row, sizeof row, "[touch] strokes=%u extent x %d..%d y %d..%d (px of 3048x2032)", n, native_touch_extent[0] / 10,
             native_touch_extent[1] / 10, native_touch_extent[2] / 10, native_touch_extent[3] / 10);
    at = put(out, at, cap, row, sizeof row);
    for (uint32_t k = n > 16 ? n - 16 : 0; k < n; ++k) {
      const volatile int32_t *r = native_touch_strokes[k & 15];
      snprintf(row, sizeof row, "TS%u t=%u.%03us %ums (%d,%d)->(%d,%d) f%d", k, (uint32_t)r[0] / 1000, (uint32_t)r[0] % 1000, (uint32_t)r[1],
               r[2] / 10, r[3] / 10, r[4] / 10, r[5] / 10, r[6]);
      at = put(out, at, cap, row, sizeof row);
    }
  }
  if (&native_swipe_stats && native_swipe_stats[3]) {
    char row[200];
    snprintf(row, sizeof row, "[swipe] done=%u first=%u.%03us last=%u.%03us frames=%u tap=%u.%03us home=%u.%03us library=%u.%03us..%u.%03us", native_swipe_stats[0],
             native_swipe_stats[1] / 1000, native_swipe_stats[1] % 1000, native_swipe_stats[2] / 1000, native_swipe_stats[2] % 1000,
             native_swipe_stats[3], native_swipe_stats[4] / 1000, native_swipe_stats[4] % 1000, native_swipe_stats[5] / 1000,
             native_swipe_stats[5] % 1000, native_swipe_stats[6] / 1000, native_swipe_stats[6] % 1000, native_swipe_stats[7] / 1000,
             native_swipe_stats[7] % 1000);
    at = put(out, at, cap, row, sizeof row);
    snprintf(row, sizeof row, "[swipe2] heavy=%u.%03us controlcenter..%u.%03us notification..%u.%03us apps..%u.%03us", native_swipe_stats[16] / 1000,
             native_swipe_stats[16] % 1000, native_swipe_stats[9] / 1000, native_swipe_stats[9] % 1000, native_swipe_stats[10] / 1000,
             native_swipe_stats[10] % 1000, native_swipe_stats[11] / 1000, native_swipe_stats[11] % 1000);
    at = put(out, at, cap, row, sizeof row);
  }
  if (&native_adreno_map_fail && native_adreno_map_fail[0][1]) {
    char row[170];
    int n = snprintf(row, sizeof row, "[map fails]");
    for (unsigned k = 0; k < 5 && native_adreno_map_fail[k][1]; ++k) n += snprintf(row + n, sizeof row - n, " %x x%u", native_adreno_map_fail[k][0], native_adreno_map_fail[k][1]);
    snprintf(row + n, sizeof row - n, " | at last: spans=%u objects=%u iova_pfn=%x handle=%x", native_adreno_map_fail[5][0], native_adreno_map_fail[5][1], native_adreno_map_fail[6][0], native_adreno_map_fail[6][1]);
    at = put(out, at, cap, row, sizeof row);
  }
  if (&native_adreno_client_stats) {
    // per client slot: live objects/peak, refused BoAllocs, last refusal status and bytes, highest mapped end in the window (MiB)
    char row[200];
    int n = snprintf(row, sizeof row, "[gpu objects]");
    for (unsigned k = 0; k < 5; ++k)
      if (native_adreno_client_stats[k][1] || native_adreno_client_stats[k][2])
        n += snprintf(row + n, sizeof row - n, " s%u %u/%u r%u %x/%u w%uM", k, native_adreno_client_stats[k][0], native_adreno_client_stats[k][1],
                      native_adreno_client_stats[k][2], native_adreno_client_stats[k][3], native_adreno_client_stats[k][4], native_adreno_client_stats[k][5]);
    at = put(out, at, cap, row, sizeof row);
  }
  if (&native_adreno_fence_wait && native_adreno_fence_wait[0]) {
    char row[160];
    snprintf(row, sizeof row, "[fence wait] calls=%u timeouts=%u last timed-out fence=%u gpu wrote=%u submitted=%u completed=%u no-job=%u refused fence=%u",
             native_adreno_fence_wait[0], native_adreno_fence_wait[1], native_adreno_fence_wait[2], native_adreno_fence_wait[3],
             native_adreno_fence_wait[4], native_adreno_fence_wait[5], native_adreno_fence_wait[6], native_adreno_fence_wait[7]);
    at = put(out, at, cap, row, sizeof row);
    // The callers' waits (int-147): the polls above run under the connection lock, the pauses between them outside it.
    if (&native_adreno_wait_outer && native_adreno_wait_outer[0]) {
      snprintf(row, sizeof row, "[fence wait] outer waits=%llu us=%llu pauses outside the lock=%llu longest=%lluus",
               (unsigned long long)native_adreno_wait_outer[0], (unsigned long long)native_adreno_wait_outer[1],
               (unsigned long long)native_adreno_wait_outer[2], (unsigned long long)native_adreno_wait_outer[3]);
      at = put(out, at, cap, row, sizeof row);
    }
  }
  // The CP's registers once a fence stopped advancing: RBBM status 0-3, interrupt, CP fault, status 1, protect, ring rptr/wptr,
  // IB1 base/rem, IB2 base/rem, BV rptr, BV IB1 base/rem, BV IB2 rem, BV IB2 base.
  // Fenced WPTR writes (NativeAdrenoRing.cpp writeWptr): writes, writes dropped at least once, repeated writes, writes still dropped.
  if (&native_adreno_wptr_fence && native_adreno_wptr_fence[0]) {
    char row[120];
    snprintf(row, sizeof row, "[gpu wptr] writes=%u dropped=%u repeats=%u lost=%u", native_adreno_wptr_fence[0], native_adreno_wptr_fence[1],
             native_adreno_wptr_fence[2], native_adreno_wptr_fence[3]);
    at = put(out, at, cap, row, sizeof row);
  }
  if (&native_adreno_unstick && native_adreno_unstick[0]) {
    char row[200];
    // [0] write-pointer retries, [1] fence of the last, [2] translation drops, [4] bus drains with ack [5]/[6], [9..11] stalls that ended after
    // the write pointer / translations / drain stage, [12] the most timeouts one stall took, [13] a wait's timeout in us.
    snprintf(row, sizeof row, "[gpu unstick] kick=%u last=%u tlb=%u drain=%u ack=%x/%x ended: kick=%u tlb=%u drain=%u longest=%u unit=%uus",
             native_adreno_unstick[0], native_adreno_unstick[1], native_adreno_unstick[2], native_adreno_unstick[4],
             native_adreno_unstick[5], native_adreno_unstick[6], native_adreno_unstick[9], native_adreno_unstick[10],
             native_adreno_unstick[11], native_adreno_unstick[12], native_adreno_unstick[13]);
    at = put(out, at, cap, row, sizeof row);
  }
  if (&native_adreno_fence_pending) {
    char row[160];
    // Fences by how long they stayed pending after their first timed-out wait: under 1, 2, 4, 8, 16, 32, 64 ms, then 64 ms or more.
    snprintf(row, sizeof row, "[gpu pending] <1=%u <2=%u <4=%u <8=%u <16=%u <32=%u <64=%u more=%u", native_adreno_fence_pending[0],
             native_adreno_fence_pending[1], native_adreno_fence_pending[2], native_adreno_fence_pending[3], native_adreno_fence_pending[4],
             native_adreno_fence_pending[5], native_adreno_fence_pending[6], native_adreno_fence_pending[7]);
    at = put(out, at, cap, row, sizeof row);
  }
  if (&native_adreno_stall && native_adreno_stall[0]) {
    char row[240];
    int n = snprintf(row, sizeof row, "[gpu stall] fence=%u n=%u", native_adreno_stall[0], native_adreno_stall[1]);
    for (unsigned k = 2; k < 24 && n > 0 && (size_t)n < sizeof row; ++k) n += snprintf(row + n, sizeof row - n, " %x", native_adreno_stall[k]);
    at = put(out, at, cap, row, sizeof row);
    // SMMU FSR, FAR lo/hi, FSYNR0, then for the BR IB1, BV IB1 and BV IB2: the dword index in the IB where the 16 words start
    // (ffff00NN: NN words before the fetch address, the IB start being unknown), then 16 words; deadbeef = not readable.
    if (&native_adreno_stall_mem)
      for (unsigned part = 0; part < 4; ++part) {
        static const char *const names[4] = {"smmu", "br ib1", "bv ib1", "bv ib2"};
        n = snprintf(row, sizeof row, "[gpu stall] %s", names[part]);
        if (part) n += snprintf(row + n, sizeof row - n, " @%x:", native_adreno_stall_mem[4 + 17 * (part - 1)]);
        const unsigned first = part ? 5 + 17 * (part - 1) : 0, count = part ? 16 : 4;
        for (unsigned k = first; k < first + count && n > 0 && (size_t)n < sizeof row; ++k) n += snprintf(row + n, sizeof row - n, " %x", native_adreno_stall_mem[k]);
        at = put(out, at, cap, row, sizeof row);
      }
    // Map handles: next at the stalled job's submission, then under the BR IB1, BV IB1, BV IB2 (>= the first: mapped after it).
    if (&native_adreno_stall_mem) {
      snprintf(row, sizeof row, "[gpu stall] handles job>=%u br=%u bv=%u bv2=%u", native_adreno_stall_mem[55], native_adreno_stall_mem[56],
               native_adreno_stall_mem[57], native_adreno_stall_mem[58]);
      at = put(out, at, cap, row, sizeof row);
    }
    // Where the stalled job's IBs hold the faulting address (NativeAdrenoSubmit findFault, searched only for a fault whose upper word is
    // 0): matches, matches followed by a 0 word, level, IB lo/hi, offset, then the words around; then the nearest base below within 1 MiB
    // followed by a 0 word, its distance, level, IB lo/hi, offset and words; then IBs and dwords read.
    if (&native_adreno_stall_fault && (native_adreno_stall_fault[30] || native_adreno_stall_fault[0])) {
      for (unsigned part = 0; part < 2; ++part) {
        int n = snprintf(row, sizeof row, "[gpu fault%s]", part ? " base" : "");
        const unsigned first = part ? 16 : 0, count = 16;
        for (unsigned k = first; k < first + count && n > 0 && (size_t)n < sizeof row; ++k) n += snprintf(row + n, sizeof row - n, " %x", native_adreno_stall_fault[k]);
        at = put(out, at, cap, row, sizeof row);
      }
    }
  }
  // The driver's fence waiters (NativeAdrenoPublish.cpp): GPU interrupts handed over, those with the fence bit, completion passes,
  // waiters woken by them, waits that slept, sleeps that hit the caller's deadline, waiters only the periodic pass woke, ring switches.
  if (&native_adreno_fence_wake && (native_adreno_fence_wake[0] || native_adreno_fence_wake[2])) {
    char row[220]; const volatile uint64_t *w = native_adreno_fence_wake;
    snprintf(row, sizeof row, "[fence wake] irq=%llu fence irq=%llu passes=%llu woken=%llu slept=%llu deadline=%llu periodic woken=%llu switches=%llu",
             w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
    at = put(out, at, cap, row, sizeof row);
  }
  // GPU job durations (UniXNU-sheng fecc4c2): counts over 8/16/33/100 ms, the 8 longest jobs since boot and the newest jobs over 8 ms.
  // src 1: the CP's stamps (gpu-timeline=1 or diag=1); src 2: the driver's clock, from submission or the ring's previous retirement.
  if (&native_adreno_job_time && native_adreno_job_time[0]) {
    char row[260]; const volatile uint32_t *t = native_adreno_job_time;
    snprintf(row, sizeof row, "[gpu jobs] timed=%u stamped=%u >8ms=%u >16ms=%u >33ms=%u >100ms=%u longest=%uus slow=%u",
             t[0], t[1], t[2], t[3], t[4], t[5], t[6], t[7]);
    at = put(out, at, cap, row, sizeof row);
    for (unsigned i = 0; i < 12; ++i) {
      const volatile uint64_t *j;
      if (i < 8) { if (!&native_adreno_long_jobs) continue; j = native_adreno_long_jobs[i]; }
      else { if (!&native_adreno_slow_jobs || i - 8 >= t[7]) continue; j = native_adreno_slow_jobs[(t[7] - 1 - (i - 8)) & 15]; }
      if (!j[1]) continue;
      snprintf(row, sizeof row, "[gpu %s] fence=%u pid=%u q=%llx ring=%u pri=%d ibs=%u KiB=%llu us=%llu src=%u lvl=%u role=%u at=%llums lat=%lluus",
               i < 8 ? "long" : "slow", (uint32_t)j[0], (uint32_t)j[3], (unsigned long long)j[4], (unsigned)(j[0] >> 40 & 15),
               (int)(j[0] >> 44 & 0xff) - 1, (unsigned)(j[0] >> 32 & 0xff), (unsigned long long)(j[2] >> 10), (unsigned long long)j[1],
               (unsigned)(j[0] >> 52 & 15), (unsigned)(j[3] >> 40 & 0xffff), (unsigned)(j[3] >> 32 & 0xff),
               (unsigned long long)(j[5] / 1000), (unsigned long long)j[6]);
      at = put(out, at, cap, row, sizeof row);
    }
  }
  if (&native_gop_wait_stats && native_gop_wait_stats[0]) {
    char row[160];
    snprintf(row, sizeof row, "[scanout wait] calls=%llu timeouts=%llu asked=%llums last=%lluus min=%lluus max=%lluus mean=%lluus", native_gop_wait_stats[0],
             native_gop_wait_stats[1], native_gop_wait_stats[2], native_gop_wait_stats[3] / 1000, native_gop_wait_stats[4] / 1000,
             native_gop_wait_stats[5] / 1000, native_gop_wait_stats[1] ? native_gop_wait_stats[6] / native_gop_wait_stats[1] / 1000 : 0);
    at = put(out, at, cap, row, sizeof row);
  }
  if (&native_adreno_view_diag && native_adreno_view_diag[0]) {
    char row[120];
    snprintf(row, sizeof row, "[bo views] calls=%u new=%u cached=%u refused=%u last=%x inside=%u", native_adreno_view_diag[0], native_adreno_view_diag[1],
             native_adreno_view_diag[2], native_adreno_view_diag[3], native_adreno_view_diag[4], native_adreno_view_diag[5]);
    at = put(out, at, cap, row, sizeof row);
  }
  if (&native_adreno_import_diag && native_adreno_import_diag[0]) {
    char row[160];
    at = put(out, at, cap, "[import]", 9);
    snprintf(row, sizeof row, "calls=%llu refused=%llu last: st=%llx stage=%llu bytes=%llx addr=%llx | first: st=%llx stage=%llu bytes=%llx addr=%llx",
             native_adreno_import_diag[0], native_adreno_import_diag[1], native_adreno_import_diag[2], native_adreno_import_diag[3],
             native_adreno_import_diag[4], native_adreno_import_diag[5], native_adreno_import_diag[6], native_adreno_import_diag[7],
             native_adreno_import_diag[8], native_adreno_import_diag[9]);
    at = put(out, at, cap, row, sizeof row);
    snprintf(row, sizeof row, "stage_now=%u refused_page pa=%llx offset=%llx", native_adreno_import_stage, native_adreno_import_fail_pa,
             native_adreno_import_fail_offset);
    at = put(out, at, cap, row, sizeof row);
    if (&native_adreno_import_live) {
      snprintf(row, sizeof row, "alive=%llu free-refused=%llu last=%llx persistent=%u plain=%u", native_adreno_import_live[0],
               native_adreno_import_live[1], native_adreno_import_live[2], &native_adreno_import_persistent ? native_adreno_import_persistent[0] : 0,
               &native_adreno_import_persistent ? native_adreno_import_persistent[1] : 0);
      at = put(out, at, cap, row, sizeof row);
      for (unsigned i = 0; i < 8; i += 2) {
        const volatile uint64_t *a = &native_adreno_import_live[3 + i * 4], *b = a + 4;
        snprintf(row, sizeof row, "I p%llu %llx+%llx h%llu s%llu | p%llu %llx+%llx h%llu s%llu", a[1] >> 40, a[0], a[1] & 0xffffffffffull, a[2],
                 a[3], b[1] >> 40, b[0], b[1] & 0xffffffffffull, b[2], b[3]);
        at = put(out, at, cap, row, sizeof row);
      }
    }
  }
  if (boot_log_reset_probe_text[0]) {
    at = put(out, at, cap, "[reset]", 8);
    at = put(out, at, cap, boot_log_reset_probe_text, sizeof boot_log_reset_probe_text);
    if (boot_log_reset_mark[0]) at = put(out, at, cap, boot_log_reset_mark, sizeof boot_log_reset_mark);
    if (boot_log_reset_watchdog[0]) at = put(out, at, cap, boot_log_reset_watchdog, sizeof boot_log_reset_watchdog);
    if (boot_log_reset_result[0]) at = put(out, at, cap, boot_log_reset_result, sizeof boot_log_reset_result);
  }
  if (boot_diag_status) {
    char row[120];
    snprintf(row, sizeof row, "[diag] status=%d files=%u skipped=%u errors=%u bytes=%u first=%u rounds=%u", boot_diag_status,
             &boot_diag_files ? boot_diag_files : 0, &boot_diag_skipped ? boot_diag_skipped : 0, &boot_diag_errors ? boot_diag_errors : 0,
             diag_bytes, diag_first, diag_rounds);
    at = put(out, at, cap, row, sizeof row);
  }
  // The signed-text fixups given as text-fixupN boot arguments: how many parsed and how many page writes they made.
  if (&cs_text_fixup_parsed && cs_text_fixup_parsed) {
    char row[64];
    snprintf(row, sizeof row, "[text fixup] parsed=%u applied=%u", cs_text_fixup_parsed, cs_text_fixup_applied);
    at = put(out, at, cap, row, sizeof row);
  }
  // Which processes were started and ended (BootProgress.c census) and the throw site of the last uncaught exception (kits BootFaultProbe.c).
  if (&boot_progress_spawn_rows) {
    static char spawn[16384];
    const size_t n = boot_progress_spawn_rows(spawn, sizeof spawn);
    if (n) {
      at = put(out, at, cap, "[spawn]", 8);
      for (char *line = spawn; *line;) {
        char *end = strchr(line, '\n');
        const size_t len = end ? (size_t)(end - line) : strlen(line);
        at = put(out, at, cap, line, len);
        if (!end) break;
        line = end + 1;
      }
    }
  }
  // The sampling profile (BootProgress.c): which processes the interrupts landed in and where, at most 6 KiB of the slot.
  if (&boot_progress_profile_rows) {
    static char profile[6144];
    const size_t n = boot_progress_profile_rows(profile, sizeof profile);
    if (n) {
      at = put(out, at, cap, "[profile]", 10);
      for (char *line = profile; *line;) {
        char *end = strchr(line, '\n');
        const size_t len = end ? (size_t)(end - line) : strlen(line);
        at = put(out, at, cap, line, len);
        if (!end) break;
        line = end + 1;
      }
    }
  }
  if (&boot_progress_panic_text && boot_progress_panic_text[0]) {
    at = put(out, at, cap, "[panic]", 8);
    at = put(out, at, cap, boot_progress_panic_text, 2048);
    if (&boot_reset_ask_text && boot_reset_ask_text[0]) at = put(out, at, cap, boot_reset_ask_text, sizeof boot_reset_ask_text);
  }
  return at;
}

// The message buffer, oldest byte first, NUL-padded to LogMsgBlocks blocks; returns the bytes copied.
static uint32_t copy_msgbuf(uint8_t *out) {
  memset(out, 0, LogMsgBlocks * LogBlock);
  struct boot_log_msgbuf *m = msgbufp;
  if (!m || !m->msg_bufc || m->msg_size <= 0) return 0;
  int size = m->msg_size, x = m->msg_bufx;
  if (x < 0 || x >= size) x = 0;
  uint32_t n = 0;
  // A buffer larger than the window (msgbuf=): its newest part.
  for (int i = size > LogMsgBlocks * LogBlock ? size - LogMsgBlocks * LogBlock : 0; i < size && n < LogMsgBlocks * LogBlock; ++i) {
    char c = m->msg_bufc[(x + i) % size];
    if (c) out[n++] = (uint8_t)c;
  }
  return n;
}

static void writer(void *arg, wait_result_t result) {
  (void)arg; (void)result;
  thread_set_thread_name(current_thread(), "boot_log");
  uint64_t first = 0, blocks = 0;
  const char *why = "";
  boot_log_state = 1;
  // The window exists once NativeUfs has read the root layout; until then the open is refused ("no root layout").
  while (!native_ufs_log_open(&first, &blocks, &why)) {
    if (strcmp(why, "no root layout")) {boot_log_open_refusal = why; boot_log_state = 3; return;}
    IOSleep(1000);
  }
  boot_log_first_lba = first;
  const uint32_t slot_count = (uint32_t)((blocks - LogSlotFirst) / LogSlotBlocks);
  if (&native_ufs_export_blocks && &native_ufs_export_write) {
    IOLockLock(export_lock);
    export_region = (uint32_t)native_ufs_export_blocks();
    IOLockUnlock(export_lock);
  }
  struct boot_log_header h;
  memset(&h, 0, sizeof h);
  memcpy(h.magic, "SHLOG001", 8);
  h.version = 4; h.header_bytes = sizeof h;
  h.export_blocks = export_region; h.export_below = export_region; h.boot_id = log_ticks(); h.first_lba = first; h.window_blocks = (uint32_t)blocks;
  h.msg_first = LogMsgFirst; h.msg_blocks = LogMsgBlocks; h.slot_first = LogSlotFirst; h.slot_blocks = LogSlotBlocks; h.slot_count = slot_count;
  h.gpt_open = h.gpt_last = &native_ufs_store_gpt_check ? native_ufs_store_gpt_check() : 0xff;
  if (&boot_progress_tag) strlcpy(h.tag, boot_progress_tag(), sizeof h.tag);
  uint64_t f = 0; __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f)); if (!f) f = 19200000;
  const uint64_t start = log_ticks();
  // The reboot-into-fastboot path, read only: PSCI features and the PMIC cell. sheng-autoreset=<seconds of log time> then writes the cell and
  // restarts once, after that round's log is on the medium, but only when the probe found the cell writable.
  uint32_t autoreset = 0;
  int reset_ok = 0, reset_tried = 0;
  if (&boot_reset_probe) {
    reset_ok = boot_reset_probe(boot_log_reset_probe_text, sizeof boot_log_reset_probe_text) == 0;
    PE_parse_boot_argn("autoreset", &autoreset, sizeof autoreset);
  }
  // sheng-diag-export=<seconds of log time>: export the diagnostic files once then (set it shortly before sheng-autoreset).
  uint32_t diag_at = 0;
  if (&boot_diag_scan && &boot_diag_stream) PE_parse_boot_argn("diag-export", &diag_at, sizeof diag_at);
  // sheng-gpu-trace-export=<seconds>: the GPU trace directory alone, every so many seconds (the first round after one period).
  uint32_t gpu_every = 0, gpu_next = 0;
  int diag_full = 0;
  if (&boot_diag_scan_gpu && &boot_diag_stream) PE_parse_boot_argn("gpu-trace-export", &gpu_every, sizeof gpu_every);
  gpu_next = gpu_every;
  uint32_t errors = 0;
  boot_log_state = 2;
  for (;;) {
    const unsigned now = (unsigned)((log_ticks() - start) / f);
    int ok = 1;
    // Text slot, then the message buffer, then the header that makes both visible.
    memset(boot_log_buffer, 0, LogSlotBlocks * LogBlock);
    compose((char *)boot_log_buffer, LogSlotBlocks * LogBlock, h.slots_written, now);
    ok &= native_ufs_log_write(LogSlotFirst + (uint64_t)(h.slots_written % slot_count) * LogSlotBlocks, LogSlotBlocks, boot_log_buffer);
    h.msg_bytes = copy_msgbuf(boot_log_buffer);
    ok &= native_ufs_log_write(LogMsgFirst, LogMsgBlocks, boot_log_buffer);
    if (ok) ++h.slots_written;
    else ++h.write_errors;
    // The newest complete export is already on the medium; the header names it.
    IOLockLock(export_lock);
    h.export_generation = export_ready; h.export_bytes = export_ready_bytes; h.export_first = export_ready_first;
    h.diag_first = diag_first; h.diag_bytes = diag_bytes;
    IOLockUnlock(export_lock);
    if (diag_at && now >= diag_at && !diag_full && boot_diag_status != 1) {
      thread_t diag;
      diag_full = 1;
      boot_diag_status = 1;
      if (kernel_thread_start_priority(diag_thread, NULL, MINPRI_KERNEL, &diag) == KERN_SUCCESS) thread_deallocate(diag);
      else boot_diag_status = -10;
    } else if (gpu_every && now >= gpu_next && !diag_full && boot_diag_status != 1) {
      thread_t diag;
      gpu_next = now + gpu_every;
      boot_diag_status = 1;
      if (kernel_thread_start_priority(diag_thread, (void *)1, MINPRI_KERNEL, &diag) == KERN_SUCCESS) thread_deallocate(diag);
      else boot_diag_status = -10;
    }
    h.uptime_s = now; h.rounds = ++boot_log_rounds; h.state = boot_log_state;
    // Every 30 rounds the GPT is read back; any change stops the writer for good.
    if (&native_ufs_store_gpt_check && !(h.rounds % 30)) h.gpt_last = native_ufs_store_gpt_check();
    memset(boot_log_buffer, 0, LogBlock);
    memcpy(boot_log_buffer, &h, sizeof h);
    ok &= native_ufs_log_write(0, 1, boot_log_buffer);
    ok &= native_ufs_log_sync();
    if (!ok) {boot_log_errors = ++errors;} else errors = 0;
    if (errors >= LogMaxErrors) {boot_log_state = 3; return;}
    if (h.gpt_last != h.gpt_open) {boot_log_state = 4; return;}
    if (autoreset && now >= autoreset && !reset_tried && ok) {
      reset_tried = 1;
      if (!reset_ok) strlcpy(boot_log_reset_result, "autoreset skipped: the probe found no writable cell", sizeof boot_log_reset_result);
      else {
        // The text is only readable if the reset is refused; on success the tablet restarts into fastboot.
        int rc = boot_reset_bootloader(boot_log_reset_result, sizeof boot_log_reset_result);
        char tail[24]; snprintf(tail, sizeof tail, " (returned %d)", rc);
        strlcat(boot_log_reset_result, tail, sizeof boot_log_reset_result);
      }
    }
    IOSleep(LogPeriodMs);
  }
}

// Called by the board page's monitor once a second; starts the writer the first time when sheng-log=1.
void boot_log_tick(unsigned now) {
  (void)now;
  if (&boot_lsstore_watch) boot_lsstore_watch();   // T48: from the first tick, before /private/var is mounted
  if (boot_log_started) return;
  boot_log_started = 1;
  // An unattended run must come back however it ends: on the desktop past its deadline (int-229 first suspected) or in a panic seconds
  // after the start, before UFS and this log exist (int-229: a duplicate class at PE_lockdown_iokit). So the first tick, independent of
  // sheng-log, marks the cell (any restart is fastboot) and arms the hypervisor's watchdog, which bites half a minute after the pings stop:
  // after the autoreset deadline, or when a panic parks the cores.
  uint32_t autoreset = 0;
  if (PE_parse_boot_argn("autoreset", &autoreset, sizeof autoreset) && autoreset && &boot_reset_probe &&
      boot_reset_probe(boot_log_reset_probe_text, sizeof boot_log_reset_probe_text) == 0) {
    if (&boot_reset_mark_bootloader) boot_reset_mark_bootloader(boot_log_reset_mark, sizeof boot_log_reset_mark);
    if (&boot_reset_watchdog) boot_reset_watchdog(autoreset + 60, boot_log_reset_watchdog, sizeof boot_log_reset_watchdog);
  }
  // The process stack worker (BootProcessWorker.c, sheng's; boot-ui-trace=1 with boot-ui-focus* naming the processes): nothing else in
  // this kernel starts it. Its captures appear as the [stacks] rows below.
  if (&boot_process_start) boot_process_start();
  uint32_t mode = 0;
  if (!PE_parse_boot_argn("log", &mode, sizeof mode) || mode != 1) return;
  if (!&native_ufs_log_open || !&native_ufs_log_write || !&native_ufs_log_sync) return;
  boot_log_buffer = (uint8_t *)IOMallocAligned(LogMsgBlocks * LogBlock, LogBlock);
  if (!boot_log_buffer) return;
  export_lock = IOLockAlloc();
  thread_t thread;
  if (kernel_thread_start_priority(writer, 0, BASEPRI_KERNEL, &thread) == KERN_SUCCESS) thread_deallocate(thread);
}
#pragma clang attribute pop
