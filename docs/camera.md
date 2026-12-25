# Cameras: a first driver

State of 2026-12-25. **iOS's Camera app shows a live picture from the ultrawide camera** (`camera=6`, see "The Camera app"). The tele camera answers,
but gives no pictures yet. The driver is also tested on the Mac against a pretended phone (`package/tests/camera.sh`). Whether photos are saved and
whether video works has not been checked.

It is off without `camera=N`. Levels 1 to 5 run once, `camera-delay` seconds (60) after the GPU, and switches everything off again:

| Boot argument | |
| --- | --- |
| `camera=1` | looks at the camera's clocks and pins; changes nothing |
| `camera=2` | also wakes the two regulator chips of the cameras (WL28681), gives the second one its address and reads their IDs; all outputs stay off |
| `camera=3` | also powers the tele and the ultrawide camera, one after the other, and reads their chip IDs |
| `camera=4` | also takes the ultrawide camera's own test picture, eight colour bars, and compares it |
| `camera=5` | also takes a real picture, with a simple exposure control |
| `camera=6` | the camera for iOS: nothing runs until an app asks (see "The Camera app") |

**With `camera=5` a small picture (40x30) of what the camera sees goes to the log.** Look at a log before passing it on. To make an image:
`python3 scripts/camera-picture.py LOG OUT.png`. With `camera=4` the rows show the colour bars.

Go up one number at a time and look at the `[camera]` rows first:

- `st` is the step reached (13: done), `err` the error of the step that failed, `at` the register or address it is about. The steps are
  `enum camera_step` in `package/CameraHw.h`. When the phone hangs, the last `[camera]` line of the kernel log names the step.
- `chips` should say `0d03 on 80 1` twice from level 2 on; `wide` should be `0355` and `tele` `38e5` from level 3 on; `bars` should be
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
- `package/CameraProbe.cpp`: the kernel's side. The writer has its own SMMU domain with one buffer in it, so a write past a picture's end
  is stopped. It takes one frame for each address it is given.
- `package/QcomCamCci.c`: the cameras' I2C, from UniXNU's QcomCamera.
- The regulator chips' bus is driven by hand over two pins, since its engine is shared with other processors.

Voltages, pins and order come from the phone's stock devicetree; a voltage is read back before it is switched on. Never written: the
calibration memories (EEPROM), the lens drives and the stabiliser. The flash LED is not touched.

## What the phone showed

- The ultrawide camera is at I2C address 0x1a, the tele camera at 0x2d.
- The link works without errors: 1203 packets a frame, no ECC or CRC errors. Bit 22 of `rx` (4000ff) is for the camera's own data lines, which
  nobody takes; it is harmless.
- The writer stops after one frame until it gets the next address and a register update.
- In the SMMU's fault register bit 10 (0x400) only names the format of the tables; it is not a fault.
- The secure world lets us use the camera's registers and streams 0x880 and 0x8a0. The colour bars come in the right order.

## The Camera app

iOS shows the app only on a phone that says it has a camera. `board.toml` describes it (`/product/camera`), and the kernel then adds
`/arm-io/isp` with a rear and a front camera (`describe()` in `package/CameraProbe.cpp`). This is on by default and touches no hardware.

Without `camera=6` the app opens black. With it, and with `disable-jobs=com.apple.none` (iOS's camera service, cameracaptured, is off
otherwise: `package/BootWatchdogPolicy.c`), these parts work together:

1. The kernel has a service named `AppleCamera` (`package/CameraService.cpp`), for cameracaptured only. A thread in `package/CameraProbe.cpp`
   keeps the ultrawide camera running while it is wanted, with three buffers: one is written, one is the latest, one is being read.
2. Because of that name cameracaptured loads the capture plug-in `/System/Library/MediaCapture/ISP.mediacapture`: `hal/CameraPlugIn.m`. It takes
   the raw frames, makes pictures of them on the CPU (`hal/CameraPicture.h`: colours, white balance, exposure) and hands them to iOS.
3. `hal/CameraHooks.m` changes some methods inside cameracaptured that expect Apple's image processor, scaler, encoder or neural engine.
4. The Camera app and cameracaptured read a copy of iOS's camera settings with those features switched off.

Two more things had to be right before iOS took the cameras (2026-12-25): `unique-model` in the device tree's `/product`, from which it takes the
name of the settings' directory, and `kern.hv_vmm_present`, which must be 0 for cameracaptured (`patches/xnu-12377/zzzzzzzzzs`): on a virtual
machine CMCapture drops the rear cameras.

On the phone the plug-in alone got 30 frames a second from the ultrawide camera for ten seconds, without errors, and needs 10 ms for a preview picture of
1440x1080. In an image built with `CAMERA_DEBUG=1` it repeats this test 90 seconds after it was loaded.

With the Camera app open (2026-12-25) both rear cameras showed the right picture, with much grain, and the front camera grey. The app asks for a preview of
4032x3024, which took 77 ms a frame, so 13 frames a second. Since then, tested on the Mac only: the plug-in averages the frames where nothing moves
(grain 12.3 -> 3.4 of 1023 in the test, no trail behind what moves), and makes the colours once for each value of the sensor before it enlarges.

Zoom is iOS's work: it takes the zoom a frame already has from the frame's `ZoomFactor` label, which the plug-in does not set, and crops the rest itself.
A plug-in that cropped without the label would zoom twice.

`scripts/build-camera-plugin.py` makes 2 to 4 for the add-on's `firmware/camera/`, and `patches/xnu-12377/zzzzzzzzzr` shows them at the
system's paths. The settings are Apple's and not in this repository. Copy them once out of the mounted system image of 24A446:

    python3 scripts/build-camera-plugin.py --take /path/to/the/mounted/system

Without that copy the image is built without the plug-in, and `camera=6` does nothing for iOS.

**All cameras of the iPhone show the ultrawide one**; the front camera shows grey. iOS thinks it is an iPhone17,4 with a wide and an ultrawide
camera at the back.

What the plug-in says is in the kernel log (`[camera-log]`), and the `[camera] service` rows count frames and errors. Built with
`CAMERA_DEBUG=1`, the plug-in also writes cameracaptured's own errors there. `package/tests/camera_plugin.sh` tests it on the Mac, with the iPhone's
list of picture formats.

The plug-in's interface and what iOS expects of it are from [Mrioosts/UniXNU-fuxi](https://github.com/Mrioosts/UniXNU-fuxi)
(`camera/FuxiIspCapture.m`, BSD-2-Clause-Patent).

## Missing

Drivers for the wide and the front camera (no public settings for their sensors were found), focus, the flash, and pictures made
on the GPU or the OPE instead of the CPU.
