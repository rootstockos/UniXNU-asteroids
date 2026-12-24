# Cameras: a first driver

State of 2026-12-25. Written and tested on the Mac against a pretended phone (`package/tests/camera.sh`), **never run on the phone**. It is a
bring-up in the kernel, not a camera for iOS: no app can use it.

It is off without `camera=N`, runs once, `camera-delay` seconds (60) after the GPU, and switches everything off again:

| Boot argument | |
| --- | --- |
| `camera=1` | looks at the camera's clocks and pins; changes nothing |
| `camera=2` | also wakes the two regulator chips of the cameras (WL28681), gives the second one its address and reads their IDs; all outputs stay off |
| `camera=3` | also powers the tele and the ultrawide camera, one after the other, and reads their chip IDs |
| `camera=4` | also takes the ultrawide camera's own test picture, eight colour bars, and compares it |
| `camera=5` | also takes a real picture, with a simple exposure control |

**With `camera=5` a small picture (40x30) of what the camera sees goes to the log.** Look at a log before passing it on. To make an image:
`python3 scripts/camera-picture.py LOG OUT.png`. With `camera=4` the rows show the colour bars.

Go up one number at a time and look at the `[camera]` rows first:

- `st` is the step reached (13: done), `err` the error of the step that failed, `at` the register or address it is about. The steps are
  `enum camera_step` in `package/CameraHw.h`. When the phone hangs, the last `[camera]` line of the kernel log names the step.
- `chips` should say `on 00 1` twice from level 2 on; `wide` should be `0355` and `tele` `38e5` from level 3 on; `bars` should be
  `WYCGMRBK` from level 4 on.
- `rx`, `path`, `writer`, `viol`, `over`, `fault`, `ecc` and `crc` are what the receiver, the writer and the SMMU noted.

## The parts

| | |
| --- | --- |
| Ultrawide | Sony IMX355, 8 MP, PHY 3, CCI 1 bus 1 |
| Tele | Samsung S5KJN5, 50 MP, PHY 2, CCI 1 bus 0; only its ID is read |
| Wide, front | Samsung S5KGN9 and S5KKD1, on CCI 0; not touched: no public settings for them were found |

- `package/CameraHw.c`: the steps. The picture is 1600x1200, RAW10, 30 a second: sensor, PHY 3, CSID 0, TFE 0's raw path, memory. The
  picture processor (OPE, ICP firmware) is not used.
- `package/CameraProbe.cpp`: the kernel's side. The writer has its own SMMU domain with two buffers in it, so a write past a picture's end
  is stopped.
- `package/QcomCamCci.c`: the cameras' I2C, from UniXNU's QcomCamera.
- The regulator chips' bus is driven by hand over two pins, since its engine is shared with other processors.

Voltages, pins and order come from the phone's stock devicetree; a voltage is read back before it is switched on. Never written: the
calibration memories (EEPROM), the lens drives and the stabiliser. The flash LED is not touched.

## What only the phone can show

- The cameras' I2C addresses: the devicetree does not have them. Seven usual ones are tried, by reading the ID.
- Whether the PHY's values suit 720 Mbit/s for each lane, and whether the receiver's layout, taken from Nothing's and Linux's sources, is
  this chip's.
- Whether the secure world lets us use the camera's registers and streams.
- The order of the colours.

## Missing for iOS

A camera in iOS needs a driver that its camera service (`cameracaptured`, switched off here) accepts, pictures in the formats it expects, which
means processing raw pictures on the GPU or the OPE, focus for the wide and tele cameras, and settings for the other sensors.
