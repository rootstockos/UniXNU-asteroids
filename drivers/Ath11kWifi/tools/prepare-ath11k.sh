#!/bin/bash
set -euo pipefail
# Lays out out/ath11k-src for the WCN6750 build: links to the pinned Linux ath11k sources with empty trace points, the two headers its sources
# include from the parent directory, and patched copies where this board needs a different value. Run after tools/prepare.sh.
cd "$(dirname "$0")/.."
L=$PWD/deps/linux
A=$L/drivers/net/wireless/ath/ath11k; O=out/ath11k-src
rm -rf $O; mkdir -p $O
for f in $A/*.c $A/*.h; do ln -s $f $O/; done
for f in spectral_common.h testmode_i.h; do ln -sf $L/drivers/net/wireless/ath/$f out/$f; done
rm -f $O/trace.h
{ echo '#ifndef LX_ATH11K_TRACE_H'; echo '#define LX_ATH11K_TRACE_H'
  grep -ohE "trace_ath11k_[a-z_0-9]+" $A/*.c $A/*.h | sort -u | while read t; do
    case $t in *_enabled) echo "#define $t() 0";;
      # The firmware's diag messages (WMI_DIAG_EVENTID, on with the QMI ini's enablefwlog): kept by src/nw_debug.c for the board's log.
      trace_ath11k_wmi_diag) echo "void nw_fw_diag(const void *data, unsigned long len);"; echo "#define $t(ab, d, n) nw_fw_diag(d, n)";;
      *) echo "#define $t(...) ((void)0)";; esac; done
  echo '#endif'; } > $O/trace.h
# The receive refill ring keeps Linux's 4096 buffers: with 1024 (Ath12kWifi halves its WCN7850 ring to save DMA window) the WCN6750
# firmware asserted in whalRecvDmaLeakRecovery right after the first scan; its per-MAC rings take 2048 each from this one.
# Sending a command is the condition of the wait in ath11k_wmi_cmd_send: that wait must evaluate it once per round and never after it has succeeded.
rm -f $O/wmi.c; sed '/^int ath11k_wmi_cmd_send(/,/^}/ s/wait_event_timeout(/wait_event_timeout_once(/' $A/wmi.c > $O/wmi.c
grep -q 'wait_event_timeout_once' $O/wmi.c || { echo "wmi.c patch missed" >&2; exit 1; }
# The firmware asks for host memory in WMI_SERVICE_READY (mem_reqs: req_id, unit size, units, flags); Qualcomm's host allocates every
# request and lists the chunks in WMI_INIT (qca-wifi-host-cmn target_if/init_deinit init_deinit_handle_host_mem_req). ath11k ignores
# them, so the WCN6750 vendor firmware would run without memory it counted on. The copy of wmi.c logs each request and, unless the
# board clears nw_wifi_wmi_mem, allocates it (units: the request's, or the peers + 1 for NUM_UNITS_IS_NUM_PEERS/ACTIVE_PEERS as the
# vendor host does, ath11k's WCN6750 config has 16 peers).
python3 - "$O/wmi.c" <<'PY'
import sys
path = sys.argv[1]
s = open(path).read()
old = """	case WMI_TAG_ARRAY_UINT32:
		if (!svc_ready->wmi_svc_bitmap_done) {"""
assert s.count(old) == 1, "wmi.c svc ready mark"
new = """	case WMI_TAG_ARRAY_STRUCT: {
		/* Ath11kWifi: the firmware's host memory requests (see tools/prepare-ath11k.sh). */
		extern unsigned nw_wifi_wmi_mem;
		const u32 *w = ptr;
		u32 n = len / 20, i;

		ath11k_info(ab, "service ready: %u host memory requests\\n", n);
		for (i = 0; i < n; i++, w += 5) {
			u32 req_id = w[1], unit = w[2], info = w[3], units = w[4], bytes, idx;
			dma_addr_t paddr;
			void *vaddr;

			if (FIELD_GET(WMI_TLV_TAG, w[0]) != WMI_TAG_WLAN_HOST_MEM_REQ)
				break;
			if (info & 0x6)
				units = 16 + 1;
			bytes = units * unit;
			ath11k_info(ab, "host memory request %u: id %u unit %u info 0x%x units %u -> %u bytes\\n",
				    i, req_id, unit, info, w[4], bytes);
			if (!nw_wifi_wmi_mem || !bytes || ab->wmi_ab.num_mem_chunks >= WMI_MAX_MEM_REQS)
				continue;
			vaddr = dma_alloc_coherent(ab->dev, bytes, &paddr, GFP_KERNEL);
			if (!vaddr) {
				ath11k_warn(ab, "host memory request %u: %u bytes not allocated\\n", i, bytes);
				continue;
			}
			idx = ab->wmi_ab.num_mem_chunks++;
			ab->wmi_ab.mem_chunks[idx].vaddr = vaddr;
			ab->wmi_ab.mem_chunks[idx].paddr = paddr;
			ab->wmi_ab.mem_chunks[idx].len = bytes;
			ab->wmi_ab.mem_chunks[idx].req_id = req_id;
		}
		break;
	}
""" + old
s = s.replace(old, new, 1)
open(path, 'w').write(s)
PY
grep -q 'host memory requests' $O/wmi.c || { echo "wmi.c mem req patch missed" >&2; exit 1; }

# The vendor's board data files are named by the board id the firmware reports (icnss2: bdwlan.bNN, three hex digits from 0x100 on);
# the copy of core.c asks for that name before board.bin.
rm -f $O/core.c
python3 - "$A/core.c" "$O/core.c" <<'PY'
import sys
src, dst = sys.argv[1], sys.argv[2]
s = open(src).read()
old = '\tret = ath11k_core_fetch_board_data_api_1(ab, bd, ATH11K_DEFAULT_BOARD_FILE);\n'
assert s.count(old) == 1, "core.c board.bin mark"
new = ('\t{\n\t\tchar vendor[24];\n\t\tu32 id = ab->qmi.target.board_id;\n'
       '\t\tsnprintf(vendor, sizeof(vendor), id < 0x100 ? "bdwlan.b%02x" : "bdwlan.b%03x", id);\n'
       '\t\tath11k_info(ab, "board id %x: trying %s\\n", id, vendor);\n'
       '\t\tret = ath11k_core_fetch_board_data_api_1(ab, bd, vendor);\n\t}\n'
       '\tif (!ret) {\n\t\tbd_api = 1;\n\t\tgoto exit;\n\t}\n' + old)
s = s.replace(old, new, 1)
# WCN6750 without idle power save (IMPS): the vendor firmware (WLAN.MSL.3.0.1) asserted in whal_wmac_transition_to_fw_ctrl when the first
# vdev woke the MAC from IMPS; icnss2 brackets that wake with a SMP2P wlan_soc_wake request this host does not make.
start = s.index('.hw_rev = ATH11K_HW_WCN6750_HW10')
at = s.index('.idle_ps = true,', start)
assert at - start < 4000, "core.c wcn6750 idle_ps mark"
s = s[:at] + '.idle_ps = false,' + s[at + len('.idle_ps = true,'):]
# A WPSS restart: nothing may service the copy engines between the crash reconfiguration's ring teardown and ath11k_ce_init_pipes. The
# board's interrupt backstop runs the CE handler whatever the CE interrupt enables say, and a CE tasklet that ran on a ring
# ath11k_hal_srng_clear had zeroed (size 0: the tail never reaches the head) spun forever (restart8 2026-12-04). ahb.c's tasklet checks
# nw_ce_quiesced; the DP interrupt groups go off too (ath11k_core_qmi_firmware_ready enables them again at its end).
old = '\tmutex_lock(&ab->core_lock);\n\tath11k_thermal_unregister(ab);\n'
assert s.count(old) == 1, "core.c reconfigure mark"
s = s.replace(old, '\tnw_ce_quiesced = 1;\n\tath11k_hif_irq_disable(ab);\n' + old, 1)
old = 'unsigned int ath11k_debug_mask;\n'
assert s.count(old) == 1, "core.c debug mask mark"
s = s.replace(old, old + 'extern int nw_ce_quiesced;\nint nw_ce_quiesced;\n', 1)
old = '\tret = ath11k_ce_init_pipes(ab);\n\tif (ret) {\n\t\tath11k_err(ab, "failed to initialize CE: %d\\n", ret);\n\t\tgoto err_firmware_stop;\n\t}\n'
assert s.count(old) == 1, "core.c ce init mark"
s = s.replace(old, old + '\tnw_ce_quiesced = 0;\n', 1)
# A WPSS restart drops the association instead of restoring it: with the station restored by ieee80211_restart_hw (peer create, reorder
# queue setup for every tid) the fresh firmware asserted in wal_ast_update_rx_entry_reorder_queue:3621 (restart14 2026-12-04). The
# connection loss is queued before the restart and runs first (ieee80211_restart_work flushes the wiphy work before it reconfigures),
# with ATH11K_FLAG_CRASH_FLUSH set again so its WMI commands fail at once instead of reaching the new firmware for a vdev and peer it
# never had; mac.c's start clears the flag as the reconfiguration begins. The supplicant then joins again as after any link loss.
old = '\t\t\tar->state = ATH11K_STATE_RESTARTING;\n\t\t\tath11k_core_halt(ar);\n\t\t\tieee80211_restart_hw(ar->hw);\n'
assert s.count(old) == 1, "core.c restart_hw mark"
s = s.replace(old, '\t\t\tar->state = ATH11K_STATE_RESTARTING;\n\t\t\tath11k_core_halt(ar);\n'
              '\t\t\tset_bit(ATH11K_FLAG_CRASH_FLUSH, &ab->dev_flags);\n'
              '\t\t\tieee80211_iterate_active_interfaces_atomic(ar->hw, IEEE80211_IFACE_ITER_NORMAL, nw_recovery_drop_link, ab);\n'
              '\t\t\tieee80211_restart_hw(ar->hw);\n', 1)
old = 'static void ath11k_core_post_reconfigure_recovery(struct ath11k_base *ab)\n'
assert s.count(old) == 1, "core.c post reconfigure mark"
s = s.replace(old, 'static void nw_recovery_drop_link(void *data, u8 *mac, struct ieee80211_vif *vif)\n{\n'
              '\tif (vif->type != NL80211_IFTYPE_STATION || !vif->cfg.assoc)\n\t\treturn;\n'
              '\tath11k_info((struct ath11k_base *)data, "recovery: dropping the association of %pM instead of restoring it\\n", mac);\n'
              '\tieee80211_connection_loss(vif);\n}\n\n' + old, 1)
open(dst, 'w').write(s)
PY
grep -q nw_recovery_drop_link $O/core.c || { echo "core.c drop link patch missed" >&2; exit 1; }
grep -q 'bdwlan.b%02x' $O/core.c || { echo "core.c patch missed" >&2; exit 1; }
grep -q 'nw_ce_quiesced = 0' $O/core.c || { echo "core.c quiesce patch missed" >&2; exit 1; }
# The CE tasklet leaves the engines alone while the crash reconfiguration has their rings down (core.c nw_ce_quiesced, above).
rm -f $O/ahb.c
python3 - "$A/ahb.c" "$O/ahb.c" <<'PY'
import sys
src, dst = sys.argv[1], sys.argv[2]
s = open(src).read()
old = '\tstruct ath11k_ce_pipe *ce_pipe = from_tasklet(ce_pipe, t, intr_tq);\n\n\tath11k_ce_per_engine_service(ce_pipe->ab, ce_pipe->pipe_num);\n'
assert s.count(old) == 1, "ahb.c ce tasklet mark"
new = ('\tstruct ath11k_ce_pipe *ce_pipe = from_tasklet(ce_pipe, t, intr_tq);\n\textern int nw_ce_quiesced;\n\n'
       '\tif (nw_ce_quiesced)\n\t\treturn;\n\tath11k_ce_per_engine_service(ce_pipe->ab, ce_pipe->pipe_num);\n')
s = s.replace(old, new, 1)
open(dst, 'w').write(s)
PY
grep -q 'nw_ce_quiesced' $O/ahb.c || { echo "ahb.c patch missed" >&2; exit 1; }
# The same for the WCN6750's CE tasklet, which is pcic.c's (the hybrid bus's MSI interrupts): the engine left alone, its interrupt
# enabled again as usual so the disable depth stays balanced.
rm -f $O/pcic.c
python3 - "$A/pcic.c" "$O/pcic.c" <<'PY'
import sys
src, dst = sys.argv[1], sys.argv[2]
s = open(src).read()
old = '\tath11k_ce_per_engine_service(ce_pipe->ab, ce_pipe->pipe_num);\n\n\tenable_irq(ce_pipe->ab->irq_num[irq_idx]);\n'
assert s.count(old) == 1, "pcic.c ce tasklet mark"
new = ('\t{\n\t\textern int nw_ce_quiesced;\n\n\t\tif (!nw_ce_quiesced)\n\t\t\tath11k_ce_per_engine_service(ce_pipe->ab, ce_pipe->pipe_num);\n\t}\n'
       '\n\tenable_irq(ce_pipe->ab->irq_num[irq_idx]);\n')
s = s.replace(old, new, 1)
open(dst, 'w').write(s)
PY
grep -q 'nw_ce_quiesced' $O/pcic.c || { echo "pcic.c patch missed" >&2; exit 1; }
# The board gives IMPS back (nw_wifi_idle_ps; wifi-idle-ps, default 1) now that the SoC wake handshake and the sleep clock are in
# place: the firmware sleeps between scans, as under the vendor host (on since wifi78; wifi-idle-ps=0 keeps it off).
python3 - "$O/core.c" <<'PY'
import sys
path = sys.argv[1]
s = open(path).read()
old = '\tab->hw_params = *hw_params;\n'
assert s.count(old) == 1, "core.c hw_params copy mark"
s = s.replace(old, old + '\t{\n\t\textern unsigned nw_wifi_idle_ps;\n\n\t\tif (nw_wifi_idle_ps)\n\t\t\tab->hw_params.idle_ps = true;\n\t}\n', 1)
open(path, 'w').write(s)
PY
grep -q 'nw_wifi_idle_ps' $O/core.c || { echo "core.c idle ps patch missed" >&2; exit 1; }
# The WCN6750 here keeps its address in NV (icnss2's use-nv-mac) and reports none, and ath11k's fallback (the devicetree's address) has
# nothing: the copy of mac.c takes the board's address (nw_board_mac, made from the chip id) for a radio whose address is not valid or
# is the vendor default 00:03:7f, as Ath12kWifi does for ath12k. Without it the interface refuses to open (-EADDRNOTAVAIL).
rm -f $O/mac.c
python3 - "$A/mac.c" "$O/mac.c" <<'PY'
import sys
src, dst = sys.argv[1], sys.argv[2]
s = open(src).read()
old = '\t\t\tar->mac_addr[4] += i;\n\t\t}\n'
assert s.count(old) == 1, "mac.c address mark"
s = s.replace(old, old + '\t\tif (!is_valid_ether_addr(ar->mac_addr) ||\n\t\t    (!ar->mac_addr[0] && ar->mac_addr[1] == 0x03 && ar->mac_addr[2] == 0x7f)) {\n'
              '\t\t\tnw_board_mac(ar->mac_addr);\n\t\t\tar->mac_addr[4] += i;\n\t\t}\n', 1)
s = s.replace('#include "mac.h"\n', '#include "mac.h"\nvoid nw_board_mac(u8 *a);\n', 1)
# No default monitor-status TLV filter at start: the vendor host (qcacld, MCL) enables status-ring TLVs only for packet logging; with
# ath11k's default the WLAN.MSL.3 firmware asserted in whalRecvDmaLeakRecovery during the first scan.
old2 = '\tret = ath11k_mac_config_mon_status_default(ar, true);\n'
assert s.count(old2) == 1, "mac.c mon status mark"
s = s.replace(old2, '\tret = 0; /* Ath11kWifi: no default monitor-status filter (see tools/prepare-ath11k.sh) */\n', 1)
# The restart's reconfiguration begins: WMI goes to the new firmware again (core.c nw_recovery_drop_link set CRASH_FLUSH).
old3 = '\tcase ATH11K_STATE_RESTARTING:\n\t\tar->state = ATH11K_STATE_RESTARTED;\n\t\tath11k_mac_wait_reconfigure(ab);\n'
assert s.count(old3) == 1, "mac.c restarting mark"
s = s.replace(old3, '\tcase ATH11K_STATE_RESTARTING:\n\t\tar->state = ATH11K_STATE_RESTARTED;\n\t\tath11k_mac_wait_reconfigure(ab);\n'
              '\t\tclear_bit(ATH11K_FLAG_CRASH_FLUSH, &ab->dev_flags);\n', 1)
# mac80211 flushes with the wiphy mutex held, and the shim's dispatcher runs no ordinary work while a mutex is held: the work that sends
# the queued management frame waited for the flush, and the flush for the frame, until its 5 s timeout. Flushing that work first lets it
# run, as ath12k's flush does (wiphy_work_flush).
old4 = '\tif (drop)\n\t\treturn;\n\n\tath11k_mac_flush_tx_complete(ar);\n'
assert s.count(old4) == 1, "mac.c flush mark"
s = s.replace(old4, '\tif (drop)\n\t\treturn;\n\n\tflush_work(&ar->wmi_mgmt_tx_work);\n\tath11k_mac_flush_tx_complete(ar);\n', 1)
assert 'void nw_board_mac' in s
open(dst, 'w').write(s)
PY
grep -q 'nw_board_mac(ar->mac_addr)' $O/mac.c || { echo "mac.c patch missed" >&2; exit 1; }
grep -q 'flush_work(&ar->wmi_mgmt_tx_work)' $O/mac.c || { echo "mac.c flush patch missed" >&2; exit 1; }
# The channel list update waits up to 20 s for the 802.11d (country) offload scan whenever ar->state_11d is not IDLE. Creating the
# station interface sets PREPARING, which only a regular scan ends; each join re-creates the interface and changes the regulatory
# domain without scanning, so the update waited the whole 20 s every time. Linux runs that work on its own thread; here all ath11k
# work shares one dispatcher, so the join waited behind it and missed its 30 s deadline (nm90, nm91b: every join timed out with no
# authentication sent), and an interface removal nested inside the wait cancelled the waiting work, a shim BUG (nm26, nm91, nm91b).
# The copy does not wait: the channel list goes to the firmware at once, as before the 11d offload support.
rm -f $O/reg.c
python3 - "$A/reg.c" "$O/reg.c" <<'PY'
import sys
src, dst = sys.argv[1], sys.argv[2]
s = open(src).read()
old = '\t\tif (ar->state_11d != ATH11K_11D_IDLE) {\n\t\t\tleft = wait_for_completion_timeout(&ar->completed_11d_scan,\n'
assert s.count(old) == 1, "reg.c 11d wait mark"
s = s.replace(old, '\t\tif (0) { /* Ath11kWifi: no 11d wait (tools/prepare-ath11k.sh) */\n'
              '\t\t\tleft = wait_for_completion_timeout(&ar->completed_11d_scan,\n', 1)
open(dst, 'w').write(s)
PY
grep -q 'if (0) { /\* Ath11kWifi: no 11d wait' $O/reg.c || { echo "reg.c patch missed" >&2; exit 1; }
# The capability reply carries the open-loop voltage the chip's CX rail needs (voltage_mv; icnss2 votes the "qcom,vreg_ol_cpr" rail, smpb3
# here, to it). ath11k decodes it and drops it: the copy of qmi.c logs it and leaves it in nw_wifi_cpr_mv for the board.
rm -f $O/qmi.c
python3 - "$A/qmi.c" "$O/qmi.c" <<'PY'
import sys
src, dst = sys.argv[1], sys.argv[2]
s = open(src).read()
old = '\tath11k_info(ab, "chip_id 0x%x chip_family 0x%x board_id 0x%x soc_id 0x%x\\n",\n'
assert s.count(old) == 1, "qmi.c chip_id mark"
s = s.replace(old, '\tif (resp.voltage_mv_valid) {\n\t\textern u32 nw_wifi_cpr_mv;\n\t\textern void nw_wifi_cpr_report(u32 mv);\n\t\tnw_wifi_cpr_mv = resp.voltage_mv;\n\t\tnw_wifi_cpr_report(resp.voltage_mv);\n'
              '\t\tath11k_info(ab, "cpr voltage %u mV\\n", resp.voltage_mv);\n\t}\n' + old, 1)
open(dst, 'w').write(s)
PY
grep -q 'nw_wifi_cpr_mv = resp.voltage_mv' $O/qmi.c || { echo "qmi.c patch missed" >&2; exit 1; }
# The host DDR ranges the firmware may copy to: icnss2 (wlfw_host_cap_send_sync) sends the WLAN IOVA window and the MSA region in the
# host capability (ddr_range, TLV 0x1F; ath11k's request ends at mem_cfg_mode). The WCN6750 vendor firmware copies frames it handles
# itself (REO "remote data") into host refill buffers (wal_rx_fill_remote_pkt) and, with no range declared, its copy refused them: the
# firmware asserted at wal_rx_offload.c:593/602 soon after a join. The board puts its ranges (start, size pairs; size 0 ends the list)
# in nw_wifi_ddr_ranges before nw_wifi_start; qmi.h stays Linux's, so the request wraps ath11k's and the element list is extended.
python3 - "$O/qmi.c" <<'PY'
import sys
path = sys.argv[1]
s = open(path).read()
fn = 'int ath11k_qmi_host_cap_send(struct ath11k_base *ab)\n'
assert s.count(fn) == 1, "qmi.c host cap mark"
helper = """/* Ath11kWifi: the host capability with the DDR ranges (see tools/prepare-ath11k.sh). */
#define NW_DDR_RANGES 3
struct nw_ddr_range { u64 start, size; };
struct nw_host_cap_req { struct qmi_wlanfw_host_cap_req_msg_v01 base; u8 ddr_range_valid; struct nw_ddr_range ddr_range[NW_DDR_RANGES]; };
u64 nw_wifi_ddr_ranges[2 * NW_DDR_RANGES];
static const struct qmi_elem_info nw_ddr_range_ei[] = {
\t{ .data_type = QMI_UNSIGNED_8_BYTE, .elem_len = 1, .elem_size = sizeof(u64), .array_type = NO_ARRAY, .tlv_type = 0,
\t  .offset = offsetof(struct nw_ddr_range, start) },
\t{ .data_type = QMI_UNSIGNED_8_BYTE, .elem_len = 1, .elem_size = sizeof(u64), .array_type = NO_ARRAY, .tlv_type = 0,
\t  .offset = offsetof(struct nw_ddr_range, size) },
\t{ .data_type = QMI_EOTI, .array_type = NO_ARRAY, .tlv_type = QMI_COMMON_TLV_TYPE },
};
static struct qmi_elem_info nw_host_cap_ei[ARRAY_SIZE(qmi_wlanfw_host_cap_req_msg_v01_ei) + 2];
static const struct qmi_elem_info *nw_host_cap_ei_get(void)
{
\tconst size_t n = ARRAY_SIZE(qmi_wlanfw_host_cap_req_msg_v01_ei) - 1;   /* without the QMI_EOTI */

\tif (nw_host_cap_ei[0].data_type)
\t\treturn nw_host_cap_ei;
\tmemcpy(nw_host_cap_ei, qmi_wlanfw_host_cap_req_msg_v01_ei, n * sizeof(nw_host_cap_ei[0]));
\tnw_host_cap_ei[n] = (struct qmi_elem_info){ .data_type = QMI_OPT_FLAG, .elem_len = 1, .elem_size = sizeof(u8),
\t\t.array_type = NO_ARRAY, .tlv_type = 0x1f, .offset = offsetof(struct nw_host_cap_req, ddr_range_valid) };
\tnw_host_cap_ei[n + 1] = (struct qmi_elem_info){ .data_type = QMI_STRUCT, .elem_len = NW_DDR_RANGES,
\t\t.elem_size = sizeof(struct nw_ddr_range), .array_type = STATIC_ARRAY, .tlv_type = 0x1f,
\t\t.offset = offsetof(struct nw_host_cap_req, ddr_range), .ei_array = nw_ddr_range_ei };
\tnw_host_cap_ei[n + 2] = qmi_wlanfw_host_cap_req_msg_v01_ei[n];
\treturn nw_host_cap_ei;
}

"""
s = s.replace(fn, helper + fn, 1)
old = ('\tret = qmi_send_request(&ab->qmi.handle, NULL, &txn,\n\t\t\t       QMI_WLANFW_HOST_CAP_REQ_V01,\n'
       '\t\t\t       QMI_WLANFW_HOST_CAP_REQ_MSG_V01_MAX_LEN,\n\t\t\t       qmi_wlanfw_host_cap_req_msg_v01_ei, &req);\n')
assert s.count(old) == 1, "qmi.c host cap send mark"
new = ('\tstruct nw_host_cap_req full;\n\tint ranges = 0;\n\n\tmemset(&full, 0, sizeof(full));\n\tfull.base = req;\n'
       '\tfor (int i = 0; i < NW_DDR_RANGES && nw_wifi_ddr_ranges[2 * i + 1]; i++, ranges++) {\n'
       '\t\tfull.ddr_range[i].start = nw_wifi_ddr_ranges[2 * i];\n\t\tfull.ddr_range[i].size = nw_wifi_ddr_ranges[2 * i + 1];\n'
       '\t\tath11k_info(ab, "host ddr range %d: 0x%llx + 0x%llx\\n", i, full.ddr_range[i].start, full.ddr_range[i].size);\n\t}\n'
       '\tfull.ddr_range_valid = ranges > 0;\n'
       '\tret = qmi_send_request(&ab->qmi.handle, NULL, &txn,\n\t\t\t       QMI_WLANFW_HOST_CAP_REQ_V01,\n'
       '\t\t\t       QMI_WLANFW_HOST_CAP_REQ_MSG_V01_MAX_LEN + 3 + NW_DDR_RANGES * 16,\n\t\t\t       nw_host_cap_ei_get(), &full);\n')
s = s.replace(old, new, 1)
open(path, 'w').write(s)
PY
grep -q 'nw_host_cap_ei_get(), &full' $O/qmi.c || { echo "qmi.c ddr range patch missed" >&2; exit 1; }
# The vendor host follows the SRING_SETUPs with an HTT RX_RING_SELECTION_CFG for every per-MAC data ring (qca-wifi-host-cmn li/dp_li.c
# dp_rxdma_ring_sel_cfg_li): which frames (FP only: control BA request, unicast and multicast data) and TLVs go to the ring, the buffer
# size and where each TLV sits in a buffer (offsets valid). ath11k sends it for that ring only in monitor mode. With the WCN6750 vendor
# firmware the host refill ring was never consumed; the copy of dp_rx.c sends the vendor's message (30 words, fw-api
# htt_rx_ring_selection_cfg_t) after each rx_mac_buf ring's setup.
rm -f $O/dp_rx.c
python3 - "$A/dp_rx.c" "$O/dp_rx.c" <<'PY'
import sys
src, dst = sys.argv[1], sys.argv[2]
s = open(src).read()
fn = 'int ath11k_dp_rx_pdev_alloc(struct ath11k_base *ab, int mac_id)\n'
assert s.count(fn) == 1, "dp_rx.c pdev alloc mark"
helper = """/* Ath11kWifi: the vendor host's RX_RING_SELECTION_CFG for a per-MAC data ring (see tools/prepare-ath11k.sh). */
#define NW_RX_SEL_WORDS 30
static int nw_htt_rx_ring_sel(struct ath11k_base *ab, u32 ring_id, int mac_id)
{
\tstruct hal_srng_params params = {};
\tstruct sk_buff *skb;
\tu32 *w;
\tint ret;

\tskb = ath11k_htc_alloc_skb(ab, NW_RX_SEL_WORDS * 4);
\tif (!skb)
\t\treturn -ENOMEM;
\tath11k_hal_srng_get_params(ab, &ab->hal.srng_list[ring_id], &params);
\tskb_put(skb, NW_RX_SEL_WORDS * 4);
\tw = (u32 *)skb->data;
\tmemset(w, 0, NW_RX_SEL_WORDS * 4);
\tw[0] = FIELD_PREP(HTT_RX_RING_SELECTION_CFG_CMD_INFO0_MSG_TYPE, HTT_H2T_MSG_TYPE_RX_RING_SELECTION_CFG) |
\t       FIELD_PREP(HTT_RX_RING_SELECTION_CFG_CMD_INFO0_PDEV_ID, DP_SW2HW_MACID(mac_id)) |
\t       FIELD_PREP(HTT_RX_RING_SELECTION_CFG_CMD_INFO0_RING_ID, HTT_RXDMA_HOST_BUF_RING) |
\t       FIELD_PREP(HTT_RX_RING_SELECTION_CFG_CMD_INFO0_SS, !!(params.flags & HAL_SRNG_FLAGS_MSI_SWAP)) |
\t       FIELD_PREP(HTT_RX_RING_SELECTION_CFG_CMD_INFO0_PS, !!(params.flags & HAL_SRNG_FLAGS_DATA_TLV_SWAP)) |
\t       BIT(26) /* rx_offsets_valid */;
\tw[1] = FIELD_PREP(HTT_RX_RING_SELECTION_CFG_CMD_INFO1_BUF_SIZE, DP_RX_BUFFER_SIZE);
\tw[4] = BIT(24) /* FLAG2 FP CTRL 1000: block ack request */;
\tw[5] = HTT_RX_FP_DATA_PKT_FILTER_TLV_FLASG3_MCAST | HTT_RX_FP_DATA_PKT_FILTER_TLV_FLASG3_UCAST;
\tw[6] = HTT_RX_FILTER_TLV_FLAGS_MPDU_START | HTT_RX_FILTER_TLV_FLAGS_MSDU_START | HTT_RX_FILTER_TLV_FLAGS_RX_PACKET |
\t       HTT_RX_FILTER_TLV_FLAGS_MSDU_END | HTT_RX_FILTER_TLV_FLAGS_MPDU_END | HTT_RX_FILTER_TLV_FLAGS_PACKET_HEADER |
\t       HTT_RX_FILTER_TLV_FLAGS_ATTENTION;
\t/* The WCN6750 buffer layout (struct hal_rx_desc_qcn9074, the vendor's RXDMA_OPTIMIZATION rx_pkt_tlvs), byte offsets of the TLVs
\t * with their tags; the packet follows the descriptor. */
#define NW_OFF(f) ((u32)offsetof(struct hal_rx_desc_qcn9074, f))
\tw[7] = (u32)sizeof(struct hal_rx_desc_qcn9074) | NW_OFF(hdr_status_tag) << 16;
\tw[8] = NW_OFF(mpdu_end_tag) | NW_OFF(mpdu_start_tag) << 16;
\tw[9] = NW_OFF(msdu_end_tag) | NW_OFF(msdu_start_tag) << 16;
\tw[10] = NW_OFF(rx_attn_tag);
#undef NW_OFF
\tath11k_info(ab, "rx ring sel mac %d ring %u: %08x %08x %08x %08x %08x %08x %08x %08x %08x\\n", mac_id, ring_id,
\t\t    w[0], w[1], w[4], w[5], w[6], w[7], w[8], w[9], w[10]);
\tret = ath11k_htc_send(&ab->htc, ab->dp.eid, skb);
\tif (ret)
\t\tdev_kfree_skb_any(skb);
\treturn ret;
}

"""
s = s.replace(fn, helper + fn, 1)
old = ('\t\t\t\tath11k_warn(ab, "failed to configure rx_mac_buf_ring%d %d\\n",\n'
       '\t\t\t\t\t    i, ret);\n\t\t\t\treturn ret;\n\t\t\t}\n')
assert s.count(old) == 1, "dp_rx.c rx_mac_buf_ring mark"
s = s.replace(old, old + '\t\t\tret = nw_htt_rx_ring_sel(ab, ring_id, mac_id + i);\n\t\t\tif (ret)\n'
              '\t\t\t\tath11k_warn(ab, "failed to send rx ring selection %d: %d\\n", i, ret);\n', 1)
open(dst, 'w').write(s)
PY
grep -q 'nw_htt_rx_ring_sel(ab, ring_id' $O/dp_rx.c || { echo "dp_rx.c patch missed" >&2; exit 1; }
# The firmware's HTT messages ath11k does not handle, with their first words.
python3 - "$O/dp_rx.c" <<'PY'
import sys
path = sys.argv[1]
s = open(path).read()
old = '\t\tath11k_warn(ab, "htt event %d not handled\\n", type);\n'
assert s.count(old) == 1, "dp_rx.c htt default mark"
s = s.replace(old, '\t\tath11k_warn(ab, "htt event %d not handled: %08x %08x %08x %08x (%u bytes)\\n", type, resp->version_msg.version,\n'
              '\t\t\t    skb->len > 4 ? ((u32 *)skb->data)[1] : 0, skb->len > 8 ? ((u32 *)skb->data)[2] : 0,\n'
              '\t\t\t    skb->len > 12 ? ((u32 *)skb->data)[3] : 0, skb->len);\n', 1)
open(path, 'w').write(s)
PY
grep -q 'not handled: %08x' $O/dp_rx.c || { echo "dp_rx.c htt default patch missed" >&2; exit 1; }
# The IV of decrypted group frames: ath11k keeps it (mac80211 checks the PN) by copying it out of the 802.11 header the chip stores in
# the receive descriptor, but the WCN6750 stores no IV there (all zero: key id 0, so mac80211 found no group key and dropped every
# broadcast/multicast frame as RX_DROP_U_UNPROTECTED, wifi86). When the copy is all zero the IV is rebuilt from the descriptor's
# mpdu_start (PN words and key id, QCN9074 layout as the WCN6750 uses), as ath12k builds it (ath12k_hal_rx_desc_get_crypto_hdr_qcn9274).
python3 - "$O/dp_rx.c" <<'PY'
import sys
path = sys.argv[1]
s = open(path).read()
old = """		memcpy(skb_push(msdu,
				ath11k_dp_rx_crypto_param_len(ar, enctype)),
		       (void *)hdr + hdr_len,
		       ath11k_dp_rx_crypto_param_len(ar, enctype));"""
assert s.count(old) == 2, "dp_rx.c crypto param copies"
s = s.replace(old, "\t\tnw_dp_rx_put_crypto_param(ar, msdu, (u8 *)hdr + hdr_len, enctype);")
mark = 'static void ath11k_dp_rx_h_undecap_nwifi('
helper = """static void nw_dp_rx_put_crypto_param(struct ath11k *ar, struct sk_buff *msdu, const u8 *stored, enum hal_encrypt_type enctype)
{
	const int len = ath11k_dp_rx_crypto_param_len(ar, enctype);
	u8 *iv = skb_push(msdu, len);
	struct hal_rx_desc *desc = ATH11K_SKB_RXCB(msdu)->rx_desc;
	int i;

	memcpy(iv, stored, len);
	if (len != IEEE80211_CCMP_HDR_LEN || !desc || ar->ab->hw_params.hw_ops->rx_desc_get_hdr_status != wcn6750_ops.rx_desc_get_hdr_status)
		return;
	for (i = 0; i < len; i++)
		if (iv[i])
			return;
	switch (enctype) {
	case HAL_ENCRYPT_TYPE_CCMP_128:
	case HAL_ENCRYPT_TYPE_CCMP_256:
	case HAL_ENCRYPT_TYPE_GCMP_128:
	case HAL_ENCRYPT_TYPE_AES_GCMP_256: {
		const u32 pn0 = __le32_to_cpu(desc->u.qcn9074.mpdu_start.pn[0]), pn1 = __le32_to_cpu(desc->u.qcn9074.mpdu_start.pn[1]);
		const u32 key_id = FIELD_GET(RX_MPDU_START_INFO12_KEY_ID, __le32_to_cpu(desc->u.qcn9074.mpdu_start.info12));

		iv[0] = pn0; iv[1] = pn0 >> 8; iv[2] = 0; iv[3] = 0x20 | ((key_id & 3) << 6);
		iv[4] = pn0 >> 16; iv[5] = pn0 >> 24; iv[6] = pn1; iv[7] = pn1 >> 8;
		break;
	}
	default:
		break;
	}
}

"""
assert s.count(mark) == 1
s = s.replace(mark, helper + mark, 1)
open(path, 'w').write(s)
PY
grep -q 'nw_dp_rx_put_crypto_param(ar, msdu' $O/dp_rx.c || { echo "dp_rx.c group IV patch missed" >&2; exit 1; }
# Receive buffer ownership history (diagnostic for wal_rx_fill_remote_pkt:593/602): every cookie dp_rx.c allocates or releases in a
# buffer idr is recorded with its call site and buffer address (src/nw_wifi.c nw_rxh_*), and the board prints the history of the buffer
# the firmware's failed copy named. fwr2 found the firmware's entry (0x8c665020, cookie bfb) while ath11k held cookie bfb at 0x8c664020.
python3 - "$O/dp_rx.c" <<'PY'
import sys
path = sys.argv[1]
s = open(path).read()
mark = '#include "peer.h"\n'
assert s.count(mark) == 1, "dp_rx.c include mark"
hook = mark + """int nw_rxh_alloc(struct idr *idr, void *ptr, int start, int end, gfp_t gfp, int line);
void nw_rxh_remove(struct idr *idr, unsigned long id, int line);
#define idr_alloc(i, p, s, e, g) nw_rxh_alloc(i, p, s, e, g, __LINE__)
#define idr_remove(i, id) nw_rxh_remove(i, id, __LINE__)
"""
s = s.replace(mark, hook, 1)
open(path, 'w').write(s)
PY
grep -q 'define idr_remove(i, id) nw_rxh_remove' $O/dp_rx.c || { echo "dp_rx.c buffer history patch missed" >&2; exit 1; }
# REO hashes received frames to REO2SW1-3 only, not REO2SW4 (as the vendor host's IPA build: WLAN_CFG_NUM_REO_RINGS_MAP 0x7 with
# IPA_OFFLOAD, which the WCN6750 builds enable; dp_reo_remap_config leaves SW4 to the IPA path). With SW4 in the hash the vendor
# firmware also took frames the host had received and recycled (fwr3: cookie 4ab freed by ath11k_dp_process_rx, reposted, then named
# by whal_reo_remote_data_ind with the old buffer), and its DMA copy out of the recycled buffer never completed
# (wal_rx_fill_remote_pkt:593/602).
rm -f $O/hw.c
python3 - "$A/hw.c" "$O/hw.c" <<'PY'
import sys
src, dst = sys.argv[1], sys.argv[2]
s = open(src).read()
fn = 'static void ath11k_hw_wcn6855_reo_setup(struct ath11k_base *ab)\n'
start = s.index(fn)
old = """	u32 ring_hash_map = HAL_HASH_ROUTING_RING_SW1 << 0 |
		HAL_HASH_ROUTING_RING_SW2 << 4 |
		HAL_HASH_ROUTING_RING_SW3 << 8 |
		HAL_HASH_ROUTING_RING_SW4 << 12 |
		HAL_HASH_ROUTING_RING_SW1 << 16 |
		HAL_HASH_ROUTING_RING_SW2 << 20 |
		HAL_HASH_ROUTING_RING_SW3 << 24 |
		HAL_HASH_ROUTING_RING_SW4 << 28;
"""
at = s.index(old, start)
assert at - start < 400, "wcn6855 reo hash map"
new = """	u32 ring_hash_map = HAL_HASH_ROUTING_RING_SW1 << 0 |
		HAL_HASH_ROUTING_RING_SW2 << 4 |
		HAL_HASH_ROUTING_RING_SW3 << 8 |
		HAL_HASH_ROUTING_RING_SW1 << 12 |
		HAL_HASH_ROUTING_RING_SW2 << 16 |
		HAL_HASH_ROUTING_RING_SW3 << 20 |
		HAL_HASH_ROUTING_RING_SW1 << 24 |
		HAL_HASH_ROUTING_RING_SW2 << 28;
	u32 ring_hash_map3 = HAL_HASH_ROUTING_RING_SW3 << 0 |
		HAL_HASH_ROUTING_RING_SW1 << 4 |
		HAL_HASH_ROUTING_RING_SW2 << 8 |
		HAL_HASH_ROUTING_RING_SW3 << 12 |
		HAL_HASH_ROUTING_RING_SW1 << 16 |
		HAL_HASH_ROUTING_RING_SW2 << 20 |
		HAL_HASH_ROUTING_RING_SW3 << 24 |
		HAL_HASH_ROUTING_RING_SW1 << 28;
"""
s = s[:at] + new + s[at + len(old):]
old3 = """	ath11k_hif_write32(ab, reo_base + HAL_REO1_DEST_RING_CTRL_IX_3,
			   ring_hash_map);
}
"""
at3 = s.index(old3, at)
s = s[:at3] + old3.replace("ring_hash_map);", "ring_hash_map3);") + s[at3 + len(old3):]
open(dst, 'w').write(s)
PY
grep -q 'ring_hash_map3);' $O/hw.c || { echo "hw.c REO ring map patch missed" >&2; exit 1; }
# Copy engines as the vendor host sets them up for the WCN6750 (qca-wifi-host-cmn ce_assignment.h host_ce_config_wlan_qca6750 and
# target_ce_config_wlan_qca6750): WMI pipes CE2 (target->host) and CE3 (host->target) carry up to 3520 bytes, and the target->host
# rings CE1 (HTT) and CE2 (WMI) have 64 and 32 receive buffers. The firmware's own engine CE8 (its copies out of host receive buffers,
# wal_rx_fill_remote_pkt) shares the hardware with these and stalled with ath11k's QCA6390 values (2048 bytes, 512 buffers).
rm -f $O/ce.c
python3 - "$A/ce.c" "$O/ce.c" <<'PY'
import sys
src, dst = sys.argv[1], sys.argv[2]
s = open(src).read()
start = s.index('const struct ce_attr ath11k_host_ce_config_qca6390[] = {')
end = s.index('};', start)
block = s[start:end]
def entry(name):
    a = block.index(name); b = block.index('},', a); return a, b
for name, edits in (('/* CE1: target->host HTT + HTC control */', [('.dest_nentries = 512,', '.dest_nentries = 64,')]),
                    ('/* CE2: target->host WMI */', [('.src_sz_max = 2048,', '.src_sz_max = 3520,'), ('.dest_nentries = 512,', '.dest_nentries = 32,')]),
                    ('/* CE3: host->target WMI (mac0) */', [('.src_sz_max = 2048,', '.src_sz_max = 3520,')])):
    a, b = entry(name); e = block[a:b]
    for old, new in edits:
        assert e.count(old) == 1, (name, old); e = e.replace(old, new)
    block = block[:a] + e + block[b:]
s = s[:start] + block + s[end:]
open(dst, 'w').write(s)
PY
grep -q '.src_sz_max = 3520,' $O/ce.c || { echo "ce.c vendor CE patch missed" >&2; exit 1; }
python3 - "$O/hw.c" <<'PY'
import sys
path = sys.argv[1]
s = open(path).read()
start = s.index('const struct ce_pipe_config ath11k_target_ce_config_wlan_qca6390[] = {')
end = s.index('};', start)
block = s[start:end]
for pipe in (2, 3):
    a = block.index('.pipenum = __cpu_to_le32(%d),' % pipe); b = block.index('},', a); e = block[a:b]
    old = '.nbytes_max = __cpu_to_le32(2048),'
    assert e.count(old) == 1, pipe
    block = block[:a] + e.replace(old, '.nbytes_max = __cpu_to_le32(3520),') + block[b:]
s = s[:start] + block + s[end:]
open(path, 'w').write(s)
PY
grep -q 'nbytes_max = __cpu_to_le32(3520)' $O/hw.c || { echo "hw.c vendor CE patch missed" >&2; exit 1; }
echo "staged ath11k sources: $PWD/$O"
