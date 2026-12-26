# Cameras

State of 2026-12-25. **iOS's Camera app shows live pictures from all four cameras** (`camera=6`, see "The Camera app"): ultrawide, main, tele and
front, at 20 to 30 frames a second. **Recording a video does not work yet.**

It is off without `camera=N`. Levels 1 to 5 run once, `camera-delay` seconds (60) after the GPU, and switches everything off again:

| Boot argument | |
| --- | --- |
| `camera=1` | looks at the camera's clocks and pins; changes nothing |
| `camera=2` | also wakes the two regulator chips of the cameras (WL28681), gives the second one its address and reads their IDs; all outputs stay off |
| `camera=3` | also powers the four cameras, one after the other, and reads their chip IDs |
| `camera=4` | also takes the ultrawide camera's own test picture, eight colour bars, and compares it |
| `camera=5` | also takes a real picture, with a simple exposure control |
| `camera=6` | the camera for iOS: nothing runs until an app asks (see "The Camera app") |

**With `camera=5` a small picture (40x30) of what the camera sees goes to the log.** Look at a log before passing it on. To make an image:
`python3 scripts/camera-picture.py LOG OUT.png`. With `camera=4` the rows show the colour bars.

Go up one number at a time and look at the `[camera]` rows first:

- `st` is the step reached (13: done), `err` the error of the step that failed, `at` the register or address it is about. The steps are
  `enum camera_step` in `package/CameraHw.h`. When the phone hangs, the last `[camera]` line of the kernel log names the step.
- `chips` should say `0d03 on 80 1` twice from level 2 on; `wide` should be `0355`, `tele` `38e5`, `main` `08e9` and `front` `4841` from level 3 on; `bars` should be
  `WYCGMRBK` from level 4 on.
- `rx`, `path`, `writer`, `viol`, `over`, `fault`, `ecc` and `crc` are what the receiver, the writer and the SMMU noted.

## The parts

| | |
| --- | --- |
| Ultrawide (0) | Sony IMX355, PHY 3, CCI 1 bus 1; 1600x1200 |
| Tele (1) | Samsung S5KJN5, PHY 2 (three-wire lanes, C-PHY), CCI 1 bus 0; 4096x3072 |
| Main (2) | Samsung S5KGN9, PHY 0 (C-PHY), CCI 0 bus 0; 4080x3072 |
| Front (3) | Samsung S5KKD1, PHY 1, CCI 0 bus 1; 3280x2464, mounted upside down compared with the iPhone's |

- `package/CameraHw.c`: the steps, with a table of the four cameras. One runs at a time, RAW10, 30 frames a second: sensor, its PHY, CSID 0, TFE 0's raw path, memory. The
  picture processor (OPE, ICP firmware) is not used.
- `package/CameraProbe.cpp`: the kernel's side. The writer has its own SMMU domain with nothing but its buffers in it, so a write past a picture's end
  is stopped. It takes one frame for each address it is given.
- `package/QcomCamCci.c`: the cameras' I2C, from UniXNU's QcomCamera.
- The regulator chips' bus is driven by hand over two pins, since its engine is shared with other processors.

- The main and the tele camera each have a motor for the lens (AW86016, 0x0c on the sensor's bus; 3.1 V and 2.8 V from output 5 of their regulator
  chip). 512 of 0 to 1023 is where the lens is without current.

Voltages, pins and order come from the phone's stock devicetree; a voltage is read back before it is switched on. Never written: the
calibration memories (EEPROM) and the stabiliser. The flash LED is not touched.

The ultrawide camera's settings are in `package/CameraHw.c`. Those of the other three sensors are the phone maker's and not in this repository.
They are listed in `proprietary-files.txt` and come with the board's other firmware files, from the same public mirror:

    python3 scripts/extract-files.py

The build makes `firmware/camera/sensors.bin` of them for the add-on, and the kernel reads it when one of these cameras is first used. Without the files
only the ultrawide camera works.

The three large sensors need 45 MB of memory in one piece, taken at the start with `camera=6`. When there is none, only the ultrawide camera works.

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
   keeps the camera that is wanted running, with three buffers: one is written, one is the latest, one is being read.
2. Because of that name cameracaptured loads the capture plug-in `/System/Library/MediaCapture/ISP.mediacapture`: `hal/CameraPlugIn.m`. It takes
   the raw frames, makes pictures of them on the CPU (`hal/CameraPicture.h`: colours, white balance, exposure) and hands them to iOS.
3. `hal/CameraHooks.m` changes some methods inside cameracaptured that expect Apple's image processor, scaler, encoder or neural engine.
4. The Camera app and cameracaptured read a copy of iOS's camera settings with those features switched off.

Two more things had to be right before iOS took the cameras (2026-12-25): `unique-model` in the device tree's `/product`, from which it takes the
name of the settings' directory, and `kern.hv_vmm_present`, which must be 0 for cameracaptured (`patches/xnu-12377/zzzzzzzzzs`): on a virtual
machine CMCapture drops the rear cameras.

On the phone the plug-in alone got 30 frames a second from the ultrawide camera for ten seconds, without errors, and needs 10 ms for a preview picture of
1440x1080.

With the Camera app open (2026-12-25) both rear cameras showed the right picture, with much grain, and the front camera grey. The app asks for a preview of
4032x3024, which took 77 ms a frame, so 13 frames a second. Making the colours once for each value of the sensor before enlarging brought that to
15 to 40 ms, about 25 frames a second.

The plug-in averages the frames against the grain. The first way to do that left a trail in a dark room when the phone moved: with the gain at 16
it took movement for grain. Now it measures how far the whole picture moved, averages each block with where it was, and learns how strong the grain
is from the frames (`picture_moved()`, `picture_calm()`, `picture_grain_seen()`). In the test's dark scene the old way kept up to 45% of the
place before, the new one less than 8%. On the phone the trail was gone (2026-12-25).

Which camera iOS sees where is in `CAMERAS` of `scripts/build-camera-plugin.py`: 0.5x is the ultrawide camera, 1x the main one, and the front camera the
front one. **The iPhone17,4 has no tele camera**, so ours sits behind 1x: from a zoom of 1.95 on the plug-in switches to it, and labels its frames as
already zoomed twice. The picture stands still while one camera takes over from another. When a camera fails twice or gives no picture for seven
seconds, the next one takes its place: the middle half of the ultrawide picture for 1x, grey for the front.

All four ran on the phone on 2026-12-25. Main and front only answered after two changes: the strong pull-up of the bus pins, which the phone's
device tree asks for, and 400 kHz instead of 1 MHz (the two were not tried one by one). The three-wire links work with the first set of values.

The frames of the large sensors are made half as wide and high first, which also takes out grain (`picture_halve()`).

A video is silent: there is no driver for the microphones, and iOS stops the camera when it cannot start one (`unable to make session active`,
561145203, seen as a video mode that stays at its first picture). `hal/CameraHooks.m` takes the sound out of the session.

### From one camera to another

Only one camera sends pictures. A switch from 1x to 2x used to take 0.82 to 0.85 s on the phone (cap10, 2026-12-25), in which the picture stood
still: 0.2 s to switch the main camera off, and then the tele camera's power and its 1559 writes of settings, 0.4 s at 400 kHz. After that the first
pictures were dark, since every start had the same short exposure. Now:

- While a rear camera runs, the kernel switches the other two on and writes their settings, a piece after each picture (`camera_idle()`). They are ready
  about two seconds after the app opens, and send nothing until they are wanted (`ready` in the second `[camera]` row, 4 each for ultrawide, tele, main, front). A
  switch before that finishes the rest first.
- A switch stops the one and starts the other. The lens that is no longer used goes to its rest afterwards.
- The plug-in starts it at a zoom of 1.95, because the app comes to 2 slowly, and names the exposure the last rear camera had.
- When the pictures stop, the cameras stay ready for three seconds: iOS stops 1x before it starts 0.5x.
- A camera that was ready and then sends nothing is started once more from the beginning, and from then on none is kept ready.

On the phone (cap11, 2026-12-25) nine switches between 1x and 2x took 0.14 to 0.16 s, from the start to the first picture; a switch right after the app
opened, before the tele camera was ready, took 0.64 s. `camera N: first frame after` in the log tells. **Not tried on the phone yet**: 0.5x and the front
camera beside ready ones, and a ready camera that sends nothing.

**The jump at the switch.** The tele camera enlarges by a little more than 2 (50 mm beside 24 mm, by the maker's list), looks in a slightly different
direction, and sits beside the main one, so near things are at another place than far ones. The plug-in (`hal/CameraAlign.h`) evens that out:

- At a switch from 1x to 2x it compares the last picture of the main camera with one of the first of the tele camera: size, turn and place. What is to be
  sharp counts four times. When the phone moves, or there is nothing to recognise, it leaves it.
- From these it learns a place and how that changes with the main lens's position, which stands for the distance. It keeps eleven numbers in
  cameracaptured's preferences (`AsteroidsCameraAlign`); whether its sandbox lets it is not known yet.
- Between a zoom of 1.3 and 1.85 the main camera's picture goes over into the part the tele camera will show. The tele camera's picture has nothing to spare
  at its edges and stays as it is, and so does 1x.

What stays: the first switch, things at another distance than what is sharp, the turn, and the way back when the app is at 1x before the main camera's
first picture comes. In the test on the Mac the picture jumps by 6.5% of its width at the first switch and by nearly nothing after it. On the phone (2026-12-26) the jump
is smaller after the first switch, by eye; the lines `1x beside 2x` in the log have the numbers, which are not looked at yet.

### Focus

Only the main and the tele camera have a lens that moves. On the phone (2026-12-25) both lenses moved, and the search ended at the top of a clear curve:
a room at 394 to 399 with the main camera and at 513 to 521 with the tele camera, something else at 751 with the main one. A tap did not
search at first (see below); since the correction tap to focus works on the phone with both cameras.

- The kernel moves it at most 128 steps a picture, puts it at 512 at the start and back there before its power goes off. When the motor does not answer,
  the camera goes on without it (`lens ffff (error)` in the third `[camera]` row). `AppleCameraNext` tells where the lens was for a picture, and
  whether it moved then.
- The plug-in searches by contrast (`hal/CameraFocus.h`): wide steps around the last place, or along the whole way when it has none, then narrow ones
  around the best. The sensors' phase pixels and the maker's calibration (in the EEPROM) are not used. A search takes one to two seconds; the
  exposure stands still meanwhile, so a search waits until it is right, but not longer than 30 frames. The first one on the phone did not wait, and
  searched a dark picture for three seconds.
- It searches when a camera starts, when the picture has become another one and is still, and when iOS asks (`FocusNow`, a tap) in the part iOS names
  (`AFWindowParams`). `LockAFNow`, `ContinuousAutoFocusNow` and `ManualFocusNow` work too.
- For a tap CMCapture sends `LockAFNow`, the window and then `FocusNow`, the last only when the camera also has the property `AutoFocusNow`. Without it
  a tap locks the focus and is reported as done.
- CMCapture's own search is not used. It takes a search as ended when a frame's metadata has `FocusPeakSumArray`, an `AFStatus` other than 2, `AFStable`
  and the request's number as `FocusNowCommandID`. iOS counts lens positions from 0 (far) to 255 (near); that the motor's higher numbers are the
  near ones is an assumption.

Built with `CAMERA_DEBUG=1`, the log has a line for each search, with the contrast at every place it looked at.

Zoom is iOS's work: it takes the zoom a frame already has from the frame's `ZoomFactor` label, which the plug-in sets only for the tele camera, and
crops the rest itself.
A plug-in that cropped without the label would zoom twice.

`scripts/build-camera-plugin.py` makes 2 to 4 for the add-on's `firmware/camera/`, and `patches/xnu-12377/zzzzzzzzzr` shows them at the
system's paths. The settings are Apple's and not in this repository. Copy them once out of the mounted system image of 24A446:

    python3 scripts/build-camera-plugin.py --take /path/to/the/mounted/system

Without that copy the image is built without the plug-in, and `camera=6` does nothing for iOS.

What the plug-in says is in the kernel log (`[camera-log]`), and the `[camera] service` rows count frames and errors. Built with
`CAMERA_DEBUG=1`, the plug-in also writes cameracaptured's own errors there, and from 90 seconds after its start on it runs every camera for eight seconds.
`package/tests/camera_plugin.sh` tests it on the Mac, with the iPhone's list of picture formats.

The plug-in's interface and what iOS expects of it are from [Mrioosts/UniXNU-fuxi](https://github.com/Mrioosts/UniXNU-fuxi)
(`camera/FuxiIspCapture.m`, BSD-2-Clause-Patent).

## Missing

Video: the only encoder is iOS's software one (VCPHEVC), which is far too slow for these pictures on all cores. When a recording ends it has more than
ten seconds of work left, and iOS starts cameracaptured again; the video is lost.

The microphones, the flash, the sensors' full
resolution, and pictures made on the GPU or the OPE instead of the CPU.
