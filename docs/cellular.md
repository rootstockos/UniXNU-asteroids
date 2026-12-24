# Cellular: what works and what is missing

State of 2026-12-24, iOS 27.0.1, variant `cellular` with `modem=3`, a SIM in slot 2. How to build it is in the README; the findings and
the evidence are in `porting.toml`, area `modem`.

Works: the modem starts and registers over LTE, CommCenter accepts it as its baseband, and the home screen shows the signal bars, beside
Wi-Fi.

**The phone cannot make emergency calls with this image.**

## Mobile data

Nothing of it works yet.

- The IPA, the block that moves packets between the modem and memory, has no driver here. The stock device tree gives
  `qcom,ipa-hw-ver = <0x17>`, by Qualcomm's numbering probably IPA 5.2 (to be checked), with registers at 0x3e00000 and firmware
  `ipa_fws` (PAS 15). `ipa/` in QcomSdx70Baseband is for IPA 5.5 of the SM8550: a start, not a drop-in.
- The bridge's data functions in `package/ModemBaseband.cpp` (`coachz_modem_data_*`, `xigua_baseband_tx_*`) refuse, and its switch for
  network sessions (`native_xigua_wds[0]`) keeps iOS from starting one.
- The carrier's attach settings (WDS 0xC8): `package/ModemGuard.c` tells iOS they were taken and drops them, since CommCenter resets the
  baseband on a refusal. They must reach the modem, or be answered truthfully, once there is data.
- The test SIM roams, so data can cost money. Test with roaming off by default and a small, known amount.

## Texts

- `ModemGuard.c` refuses every message that sends, and every one it does not know. Taking that away is a decision of its own.
- Receiving was not tried.

## Calls

- Dialling, supplementary services and USSD are refused by `ModemGuard.c`. Incoming calls were not tried.
- Calls over LTE need IMS, which needs the data path. The bridge's switches for IMS and voice are off.
- The sound between the modem and the audio DSP is not set up.
- Emergency calls need all of this, and must be checked without calling an emergency number.

## SIM

- A PIN is never sent and iOS's PIN requests are refused: a SIM that asks for one stays locked.
- Slot 1 has not read a card yet. Whether that is the slot, its power or the card's contact is open.
- After a card's power was switched off and on, the modem did not register again within 160 s.
- eSIM and two SIMs at once were not tried.

## Modem

- What it writes to its storage is lost at the restart, on purpose: those partitions hold the IMEI and the calibration.
- After a crash of the modem the log says why, and it stays down until the phone restarts.
- With the bridge on, the modem's thread wakes at least every 10 ms. That costs battery and needs a real wake-up; sleep was not tried.
- Location was not tried.

## iOS

- Whether Settings > General > About shows the IMEI and the carrier has not been checked.
- The boot ticket and three calibration files CommCenter's updater asks for are placeholders that say so. An iOS update may ask for more.
- The unique device ID differs from the one of images without the variant.
- QcomSdx70Baseband is pinned at 899fb78, the version tested. Upstream had seven newer commits on 2026-12-24 (up to 44c105b), mostly for
  the SM8550's data path; they were not tried here.
