# Cellular: what works and what is missing

State of 2026-12-24, iOS 27.0.1, variant `cellular` with `modem=3`, a SIM in slot 2. How to build it is in the README; the findings and
the evidence are in `porting.toml`, area `modem`.

Works: the modem starts and registers over LTE, CommCenter accepts it as its baseband, and the home screen shows the signal bars, beside
Wi-Fi.

**The phone cannot make emergency calls with this image.**

## Mobile data

Written, tested on the Mac against pretended hardware (`package/tests/modem_ipa.sh`), **not yet run on the phone**.

- `package/ModemIpa.cpp` drives the IPA (5.2), the block that moves packets between the modem and memory: clock, firmware
  (`ipa_fws` of the modem partition), SMMU, rings, tables, the talk with the modem, packets both ways. Off without `modem-data`:

  | Boot argument | |
  | --- | --- |
  | `modem-data=1` | everything up to open packet channels; iOS cannot start a network session, so nothing goes over the SIM |
  | `modem-data=2` | iOS starts sessions itself, by its own switches (Cellular Data, Data Roaming). **This can cost money** |
  | `modem-data-mb=N` | at most N megabytes for each start of the phone, both ways together; 20 without it, 0 for no limit |

- At the limit nothing is sent, passed on or started any more. The network's count can be a little higher: what it had sent already.
  A restart begins a new count.
- The log's rows `[modem] data` have the stage reached (`st`, negative for the step that failed; the list is in `ModemIpa.cpp`), and the
  row `iOS may` the sessions started and why the last one was not.
- iOS keeps data off while the SIM roams, unless Data Roaming is on: in the logs of 2026-12-24 it never asked for a session. IMS and a
  few connections of its own may follow other rules, so the limit matters with roaming off too.
- With `modem-data=2` the carrier's attach settings (WDS 0xC8) go to the modem. When it refuses them iOS is still told yes, since
  CommCenter resets the baseband otherwise; the log has the error. Without data they are dropped as before.
- Open: whether the modem writes the rules for outgoing packets itself on this phone, or asks for them (both are handled). The driver
  polls: about 1 ms while packets move, 10 ms otherwise. iOS counts ten interfaces, the bridge has four (`pdp_ip0` to `pdp_ip3`).

## Texts

Not yet tried on the phone.

- `modem-sms=1` turns on iOS's text service, to receive: `ModemGuard.c` refused iOS's question whether the service is ready (WMS 0x5C),
  and iOS then keeps texts off in both directions. A text that arrives is acknowledged and is then only on this phone.
- `modem-sms-send=N`, with `modem-sms=1`, lets at most N texts out for each start of the phone. iOS sends some by itself, to register the
  number for iMessage and FaceTime, and those count too. Without it none goes out.
- Texts on the SIM are not deleted, and other ways to send (from the modem's own memory) stay refused.

## Calls

- Dialling, supplementary services and USSD are refused by `ModemGuard.c`. Incoming calls were not tried.
- Calls over LTE need IMS. iOS has its own (the SIP part of CommCenter), over a network session of its own, so the data path comes first.
  The bridge's switches for IMS and voice, for boards where the bridge keeps that session, are off.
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
